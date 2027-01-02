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

// Different: a number of octaves that is none counts as 1, setStdDeviation() is seen in the attribute at once; zoomAndPan is not in SVG 2
constexpr const char* k_filters = R"_(<!doctype html><meta charset=utf-8><svg id=s width=100 height=50><filter id=f><feBlend id=bl in=SourceGraphic in2=b mode=color-dodge result=r1 x=1 y="5%" /><feColorMatrix id=cm type=saturate values="0.5 1, 2"/><feComponentTransfer id=ct><feFuncR id=fr type=table tableValues="0 .5 1"/><feFuncG/><feFuncB/><feFuncA slope=2 /></feComponentTransfer><feComposite id=co operator=arithmetic k1=".5" k2=2 /><feConvolveMatrix id=cv order="3 5" kernelMatrix="1 2 3" preserveAlpha=true targetX=1 edgeMode=wrap kernelUnitLength=2 /><feDiffuseLighting id=dl surfaceScale=3><feDistantLight id=li azimuth=45 /></feDiffuseLighting><feDisplacementMap id=dm scale=10 xChannelSelector=G /><feDropShadow id=ds stdDeviation="1 2" dx=5 /><feFlood id=fl /><feGaussianBlur id=gb stdDeviation=3 /><feImage id=im href="#a" /><feMerge><feMergeNode id=mn in=x /></feMerge><feMorphology id=mo operator=dilate radius="4,5"/><feOffset id=of dx=1.5 /><feSpecularLighting id=sl specularExponent=20><fePointLight id=pl x=1 /><feSpotLight id=sp pointsAtX=3 /></feSpecularLighting><feTile id=ti /><feTurbulence id=tu type=fractalNoise baseFrequency="0.25 0.5" numOctaves=3 stitchTiles=stitch seed=7 /></filter><view id=vw viewBox="1 2 3 4" /></svg><script>var lines = [], said = l => lines.push(...String(l).split('\n'))</script>
<script>const o=[]; const $=i=>document.getElementById(i), N='http://www.w3.org/2000/svg', E=n=>document.createElementNS(N,n), t=(n,f)=>{let r; try{r=f()}catch(e){r='!'+e.name} o.push(n+'='+r)};
const names='SVGComponentTransferFunctionElement SVGFEBlendElement SVGFEColorMatrixElement SVGFEComponentTransferElement SVGFECompositeElement SVGFEConvolveMatrixElement SVGFEDiffuseLightingElement SVGFEDisplacementMapElement SVGFEDistantLightElement SVGFEDropShadowElement SVGFEFloodElement SVGFEFuncAElement SVGFEFuncBElement SVGFEFuncGElement SVGFEFuncRElement SVGFEGaussianBlurElement SVGFEImageElement SVGFEMergeElement SVGFEMergeNodeElement SVGFEMorphologyElement SVGFEOffsetElement SVGFEPointLightElement SVGFESpecularLightingElement SVGFESpotLightElement SVGFETileElement SVGFETurbulenceElement SVGViewElement'.split(' ').filter(n=>n in window), val=v=>v&&typeof v==='object'?v.numberOfItems!==undefined?'['+Array.from(v,x=>x.value).join(' ')+']':v.unitType!==undefined?v.valueAsString:'baseVal' in v?v.constructor.name+' '+val(v.baseVal)+'/'+val(v.animVal):v instanceof SVGRect?'rect':v.constructor.name:v;
t('names',()=>names);
for(const n of names){const C=window[n];
t(n,()=>[Object.getPrototypeOf(C).name,Object.getPrototypeOf(C.prototype)===Object.getPrototypeOf(C).prototype,Object.prototype.toString.call(C.prototype),C.length,Object.getOwnPropertyNames(C.prototype).filter(k=>!/^SVG_|^zoomAndPan/.test(k)).sort()].join('|'));
t(n+' const',()=>Object.getOwnPropertyNames(C).filter(k=>/^SVG_/.test(k)&&!/ZOOM/.test(k)).map(k=>k+':'+C[k]+(C.prototype[k]===C[k]?'':'!')));
t(n+' new',()=>new C)}
for(const e of document.querySelectorAll('filter *, view')){const n=e.localName;t('set '+n+' '+e.constructor.name,()=>{const r=[];for(let p=Object.getPrototypeOf(e);p!==SVGElement.prototype;p=Object.getPrototypeOf(p))for(const k of Object.keys(p).sort())if(!/^SVG_|^zoom/.test(k)&&typeof e[k]!=='function')r.push(k+':'+val(e[k]));return r.join('|')});
t('def '+n,()=>{const d=E(n),r=[];for(let p=Object.getPrototypeOf(d);p!==SVGElement.prototype;p=Object.getPrototypeOf(p))for(const k of Object.keys(p).sort())if(!/^SVG_/.test(k)&&!/^(x|y|width|height|viewBox|zoomAndPan)$/.test(k)&&typeof d[k]!=='function')r.push(k+':'+val(d[k]));return [d.constructor.name,...r].join('|')})}
t('unknown',()=>['feFoo','feblend','FEBLEND','RECT','clippath','svg','div','foreignObject','SVG'].map(n=>E(n).constructor.name));t('html',()=>['svg','rect','DIV','Span'].map(n=>document.createElement(n).constructor.name+' '+document.createElementNS('http://www.w3.org/1999/xhtml',n).constructor.name));t('new',()=>[()=>new SVGElement,()=>new SVGRectElement,()=>new (class extends SVGGElement{})].map(f=>{try{return String(f())}catch(e){return e.name}}));
t('same',()=>[$('gb').stdDeviationX===$('gb').stdDeviationX,$('bl').in1===$('bl').in1,$('bl') instanceof SVGElement,$('bl') instanceof SVGGraphicsElement,$('bl').in===undefined]);
const W=(e,a,f)=>{let r;try{f();r='ok'}catch(x){r=x.name}return r+' '+e.getAttribute(a)};
t('blur',()=>{const g=$('gb'),r=[];r.push(W(g,'stdDeviation',()=>g.stdDeviationX.baseVal=5),W(g,'stdDeviation',()=>g.stdDeviationY.baseVal=1.5),W(g,'stdDeviation',()=>g.setStdDeviation(7,8)),W(g,'stdDeviation',()=>g.setStdDeviation(7)),W(g,'stdDeviation',()=>g.setStdDeviation('a',1)),W(g,'stdDeviation',()=>g.setStdDeviation(NaN,1)),W(g,'stdDeviation',()=>g.setStdDeviation(2,2)),W(g,'stdDeviation',()=>$('ds').setStdDeviation(1,1)),$('ds').getAttribute('stdDeviation'));return r.join('|')});
t('pair',()=>{const c=$('cv'),r=[];for(const v of ['3','3 4','3,4','','a','3 b','1 2 3','3.7','-2','3 , 4',' 5 ']){c.setAttribute('order',v);c.setAttribute('kernelUnitLength',v);r.push(v+':'+[c.orderX.baseVal,c.orderY.baseVal,c.kernelUnitLengthX.baseVal,c.kernelUnitLengthY.baseVal])}c.removeAttribute('order');r.push(W(c,'order',()=>c.orderX.baseVal=5),W(c,'order',()=>c.orderY.baseVal=4.9),W(c,'order',()=>c.orderY.baseVal=-4),W(c,'order',()=>c.orderY.baseVal='x'));return r.join('|')});
t('int',()=>{const e=$('tu'),r=[];for(const v of ['2','2.5','-1','x','1e2',' 4 ','+3','']){e.setAttribute('numOctaves',v);r.push(v+':'+e.numOctaves.baseVal)}r.push(W(e,'numOctaves',()=>e.numOctaves.baseVal=9.9),W(e,'numOctaves',()=>e.numOctaves.animVal=3),W(e,'seed',()=>e.seed.baseVal=0.5),W(e,'seed',()=>e.seed.baseVal='q'));return r.join('|')});
t('bool',()=>{const e=$('cv'),p=e.preserveAlpha,r=[];for(const v of ['true','false','TRUE','1',' true','']){e.setAttribute('preserveAlpha',v);r.push(v+':'+p.baseVal)}e.removeAttribute('preserveAlpha');r.push(p.baseVal,W(e,'preserveAlpha',()=>p.baseVal=1),p.animVal,W(e,'preserveAlpha',()=>p.baseVal=false),String(p),W(e,'preserveAlpha',()=>new SVGAnimatedBoolean),W(e,'preserveAlpha',()=>new SVGAnimatedInteger));return r.join('|')});
t('enum',()=>{const e=$('bl'),r=[];for(const v of ['luminosity','normal','NORMAL','x','overlay']){e.setAttribute('mode',v);r.push(v+':'+e.mode.baseVal)}r.push(W(e,'mode',()=>e.mode.baseVal=16),W(e,'mode',()=>e.mode.baseVal=17),W(e,'mode',()=>e.mode.baseVal=0));const c=$('co');for(const v of ['over','in','out','atop','xor','arithmetic','lighter']){c.setAttribute('operator',v);r.push(v+':'+c.operator.baseVal)}r.push(W(c,'operator',()=>c.operator.baseVal=7),W(c,'operator',()=>c.operator.baseVal=5));return r.join('|')});
t('str',()=>{const e=$('bl'),r=[];r.push(W(e,'in',()=>e.in1.baseVal='zz'),W(e,'in2',()=>e.in2.baseVal=5),W(e,'result',()=>e.result.baseVal=''),W(e,'x',()=>e.x.baseVal.value=3),W($('im'),'href',()=>$('im').href.baseVal='#b'));return r.join('|')});
t('list',()=>{const e=$('cm'),l=e.values.baseVal,r=[];l[0].value=9;r.push(e.getAttribute('values'));const n=$('s').createSVGNumber();n.value=4;l.appendItem(n);r.push(e.getAttribute('values'));return r.join('|')});
said(o.join('\n'))</script>)_";
constexpr const char* k_filters_lines = R"_(names=SVGComponentTransferFunctionElement,SVGFEBlendElement,SVGFEColorMatrixElement,SVGFEComponentTransferElement,SVGFECompositeElement,SVGFEConvolveMatrixElement,SVGFEDiffuseLightingElement,SVGFEDisplacementMapElement,SVGFEDistantLightElement,SVGFEDropShadowElement,SVGFEFloodElement,SVGFEFuncAElement,SVGFEFuncBElement,SVGFEFuncGElement,SVGFEFuncRElement,SVGFEGaussianBlurElement,SVGFEImageElement,SVGFEMergeElement,SVGFEMergeNodeElement,SVGFEMorphologyElement,SVGFEOffsetElement,SVGFEPointLightElement,SVGFESpecularLightingElement,SVGFESpotLightElement,SVGFETileElement,SVGFETurbulenceElement,SVGViewElement
SVGComponentTransferFunctionElement=SVGElement|true|[object SVGComponentTransferFunctionElement]|0|amplitude,constructor,exponent,intercept,offset,slope,tableValues,type
SVGComponentTransferFunctionElement const=SVG_FECOMPONENTTRANSFER_TYPE_UNKNOWN:0,SVG_FECOMPONENTTRANSFER_TYPE_IDENTITY:1,SVG_FECOMPONENTTRANSFER_TYPE_TABLE:2,SVG_FECOMPONENTTRANSFER_TYPE_DISCRETE:3,SVG_FECOMPONENTTRANSFER_TYPE_LINEAR:4,SVG_FECOMPONENTTRANSFER_TYPE_GAMMA:5
SVGComponentTransferFunctionElement new=!TypeError
SVGFEBlendElement=SVGElement|true|[object SVGFEBlendElement]|0|constructor,height,in1,in2,mode,result,width,x,y
SVGFEBlendElement const=SVG_FEBLEND_MODE_UNKNOWN:0,SVG_FEBLEND_MODE_NORMAL:1,SVG_FEBLEND_MODE_MULTIPLY:2,SVG_FEBLEND_MODE_SCREEN:3,SVG_FEBLEND_MODE_DARKEN:4,SVG_FEBLEND_MODE_LIGHTEN:5,SVG_FEBLEND_MODE_OVERLAY:6,SVG_FEBLEND_MODE_COLOR_DODGE:7,SVG_FEBLEND_MODE_COLOR_BURN:8,SVG_FEBLEND_MODE_HARD_LIGHT:9,SVG_FEBLEND_MODE_SOFT_LIGHT:10,SVG_FEBLEND_MODE_DIFFERENCE:11,SVG_FEBLEND_MODE_EXCLUSION:12,SVG_FEBLEND_MODE_HUE:13,SVG_FEBLEND_MODE_SATURATION:14,SVG_FEBLEND_MODE_COLOR:15,SVG_FEBLEND_MODE_LUMINOSITY:16
SVGFEBlendElement new=!TypeError
SVGFEColorMatrixElement=SVGElement|true|[object SVGFEColorMatrixElement]|0|constructor,height,in1,result,type,values,width,x,y
SVGFEColorMatrixElement const=SVG_FECOLORMATRIX_TYPE_UNKNOWN:0,SVG_FECOLORMATRIX_TYPE_MATRIX:1,SVG_FECOLORMATRIX_TYPE_SATURATE:2,SVG_FECOLORMATRIX_TYPE_HUEROTATE:3,SVG_FECOLORMATRIX_TYPE_LUMINANCETOALPHA:4
SVGFEColorMatrixElement new=!TypeError
SVGFEComponentTransferElement=SVGElement|true|[object SVGFEComponentTransferElement]|0|constructor,height,in1,result,width,x,y
SVGFEComponentTransferElement const=
SVGFEComponentTransferElement new=!TypeError
SVGFECompositeElement=SVGElement|true|[object SVGFECompositeElement]|0|constructor,height,in1,in2,k1,k2,k3,k4,operator,result,width,x,y
SVGFECompositeElement const=SVG_FECOMPOSITE_OPERATOR_UNKNOWN:0,SVG_FECOMPOSITE_OPERATOR_OVER:1,SVG_FECOMPOSITE_OPERATOR_IN:2,SVG_FECOMPOSITE_OPERATOR_OUT:3,SVG_FECOMPOSITE_OPERATOR_ATOP:4,SVG_FECOMPOSITE_OPERATOR_XOR:5,SVG_FECOMPOSITE_OPERATOR_ARITHMETIC:6
SVGFECompositeElement new=!TypeError
SVGFEConvolveMatrixElement=SVGElement|true|[object SVGFEConvolveMatrixElement]|0|bias,constructor,divisor,edgeMode,height,in1,kernelMatrix,kernelUnitLengthX,kernelUnitLengthY,orderX,orderY,preserveAlpha,result,targetX,targetY,width,x,y
SVGFEConvolveMatrixElement const=SVG_EDGEMODE_UNKNOWN:0,SVG_EDGEMODE_DUPLICATE:1,SVG_EDGEMODE_WRAP:2,SVG_EDGEMODE_NONE:3
SVGFEConvolveMatrixElement new=!TypeError
SVGFEDiffuseLightingElement=SVGElement|true|[object SVGFEDiffuseLightingElement]|0|constructor,diffuseConstant,height,in1,kernelUnitLengthX,kernelUnitLengthY,result,surfaceScale,width,x,y
SVGFEDiffuseLightingElement const=
SVGFEDiffuseLightingElement new=!TypeError
SVGFEDisplacementMapElement=SVGElement|true|[object SVGFEDisplacementMapElement]|0|constructor,height,in1,in2,result,scale,width,x,xChannelSelector,y,yChannelSelector
SVGFEDisplacementMapElement const=SVG_CHANNEL_UNKNOWN:0,SVG_CHANNEL_R:1,SVG_CHANNEL_G:2,SVG_CHANNEL_B:3,SVG_CHANNEL_A:4
SVGFEDisplacementMapElement new=!TypeError
SVGFEDistantLightElement=SVGElement|true|[object SVGFEDistantLightElement]|0|azimuth,constructor,elevation
SVGFEDistantLightElement const=
SVGFEDistantLightElement new=!TypeError
SVGFEDropShadowElement=SVGElement|true|[object SVGFEDropShadowElement]|0|constructor,dx,dy,height,in1,result,setStdDeviation,stdDeviationX,stdDeviationY,width,x,y
SVGFEDropShadowElement const=
SVGFEDropShadowElement new=!TypeError
SVGFEFloodElement=SVGElement|true|[object SVGFEFloodElement]|0|constructor,height,result,width,x,y
SVGFEFloodElement const=
SVGFEFloodElement new=!TypeError
SVGFEFuncAElement=SVGComponentTransferFunctionElement|true|[object SVGFEFuncAElement]|0|constructor
SVGFEFuncAElement const=
SVGFEFuncAElement new=!TypeError
SVGFEFuncBElement=SVGComponentTransferFunctionElement|true|[object SVGFEFuncBElement]|0|constructor
SVGFEFuncBElement const=
SVGFEFuncBElement new=!TypeError
SVGFEFuncGElement=SVGComponentTransferFunctionElement|true|[object SVGFEFuncGElement]|0|constructor
SVGFEFuncGElement const=
SVGFEFuncGElement new=!TypeError
SVGFEFuncRElement=SVGComponentTransferFunctionElement|true|[object SVGFEFuncRElement]|0|constructor
SVGFEFuncRElement const=
SVGFEFuncRElement new=!TypeError
SVGFEGaussianBlurElement=SVGElement|true|[object SVGFEGaussianBlurElement]|0|constructor,height,in1,result,setStdDeviation,stdDeviationX,stdDeviationY,width,x,y
SVGFEGaussianBlurElement const=
SVGFEGaussianBlurElement new=!TypeError
SVGFEImageElement=SVGElement|true|[object SVGFEImageElement]|0|constructor,height,href,preserveAspectRatio,result,width,x,y
SVGFEImageElement const=
SVGFEImageElement new=!TypeError
SVGFEMergeElement=SVGElement|true|[object SVGFEMergeElement]|0|constructor,height,result,width,x,y
SVGFEMergeElement const=
SVGFEMergeElement new=!TypeError
SVGFEMergeNodeElement=SVGElement|true|[object SVGFEMergeNodeElement]|0|constructor,in1
SVGFEMergeNodeElement const=
SVGFEMergeNodeElement new=!TypeError
SVGFEMorphologyElement=SVGElement|true|[object SVGFEMorphologyElement]|0|constructor,height,in1,operator,radiusX,radiusY,result,width,x,y
SVGFEMorphologyElement const=SVG_MORPHOLOGY_OPERATOR_UNKNOWN:0,SVG_MORPHOLOGY_OPERATOR_ERODE:1,SVG_MORPHOLOGY_OPERATOR_DILATE:2
SVGFEMorphologyElement new=!TypeError
SVGFEOffsetElement=SVGElement|true|[object SVGFEOffsetElement]|0|constructor,dx,dy,height,in1,result,width,x,y
SVGFEOffsetElement const=
SVGFEOffsetElement new=!TypeError
SVGFEPointLightElement=SVGElement|true|[object SVGFEPointLightElement]|0|constructor,x,y,z
SVGFEPointLightElement const=
SVGFEPointLightElement new=!TypeError
SVGFESpecularLightingElement=SVGElement|true|[object SVGFESpecularLightingElement]|0|constructor,height,in1,kernelUnitLengthX,kernelUnitLengthY,result,specularConstant,specularExponent,surfaceScale,width,x,y
SVGFESpecularLightingElement const=
SVGFESpecularLightingElement new=!TypeError
SVGFESpotLightElement=SVGElement|true|[object SVGFESpotLightElement]|0|constructor,limitingConeAngle,pointsAtX,pointsAtY,pointsAtZ,specularExponent,x,y,z
SVGFESpotLightElement const=
SVGFESpotLightElement new=!TypeError
SVGFETileElement=SVGElement|true|[object SVGFETileElement]|0|constructor,height,in1,result,width,x,y
SVGFETileElement const=
SVGFETileElement new=!TypeError
SVGFETurbulenceElement=SVGElement|true|[object SVGFETurbulenceElement]|0|baseFrequencyX,baseFrequencyY,constructor,height,numOctaves,result,seed,stitchTiles,type,width,x,y
SVGFETurbulenceElement const=SVG_TURBULENCE_TYPE_UNKNOWN:0,SVG_TURBULENCE_TYPE_FRACTALNOISE:1,SVG_TURBULENCE_TYPE_TURBULENCE:2,SVG_STITCHTYPE_UNKNOWN:0,SVG_STITCHTYPE_STITCH:1,SVG_STITCHTYPE_NOSTITCH:2
SVGFETurbulenceElement new=!TypeError
SVGViewElement=SVGElement|true|[object SVGViewElement]|0|constructor,preserveAspectRatio,viewBox
SVGViewElement const=
SVGViewElement new=!TypeError
set feBlend SVGFEBlendElement=height:SVGAnimatedLength 100%/100%|in1:SVGAnimatedString SourceGraphic/SourceGraphic|in2:SVGAnimatedString b/b|mode:SVGAnimatedEnumeration 7/7|result:SVGAnimatedString r1/r1|width:SVGAnimatedLength 100%/100%|x:SVGAnimatedLength 1/1|y:SVGAnimatedLength 5%/5%
def feBlend=SVGFEBlendElement|in1:SVGAnimatedString /|in2:SVGAnimatedString /|mode:SVGAnimatedEnumeration 1/1|result:SVGAnimatedString /
set feColorMatrix SVGFEColorMatrixElement=height:SVGAnimatedLength 100%/100%|in1:SVGAnimatedString /|result:SVGAnimatedString /|type:SVGAnimatedEnumeration 2/2|values:SVGAnimatedNumberList [0.5 1 2]/[0.5 1 2]|width:SVGAnimatedLength 100%/100%|x:SVGAnimatedLength 0%/0%|y:SVGAnimatedLength 0%/0%
def feColorMatrix=SVGFEColorMatrixElement|in1:SVGAnimatedString /|result:SVGAnimatedString /|type:SVGAnimatedEnumeration 1/1|values:SVGAnimatedNumberList []/[]
set feComponentTransfer SVGFEComponentTransferElement=height:SVGAnimatedLength 100%/100%|in1:SVGAnimatedString /|result:SVGAnimatedString /|width:SVGAnimatedLength 100%/100%|x:SVGAnimatedLength 0%/0%|y:SVGAnimatedLength 0%/0%
def feComponentTransfer=SVGFEComponentTransferElement|in1:SVGAnimatedString /|result:SVGAnimatedString /
set feFuncR SVGFEFuncRElement=amplitude:SVGAnimatedNumber 1/1|exponent:SVGAnimatedNumber 1/1|intercept:SVGAnimatedNumber 0/0|offset:SVGAnimatedNumber 0/0|slope:SVGAnimatedNumber 1/1|tableValues:SVGAnimatedNumberList [0 0.5 1]/[0 0.5 1]|type:SVGAnimatedEnumeration 2/2
def feFuncR=SVGFEFuncRElement|amplitude:SVGAnimatedNumber 1/1|exponent:SVGAnimatedNumber 1/1|intercept:SVGAnimatedNumber 0/0|offset:SVGAnimatedNumber 0/0|slope:SVGAnimatedNumber 1/1|tableValues:SVGAnimatedNumberList []/[]|type:SVGAnimatedEnumeration 1/1
set feFuncG SVGFEFuncGElement=amplitude:SVGAnimatedNumber 1/1|exponent:SVGAnimatedNumber 1/1|intercept:SVGAnimatedNumber 0/0|offset:SVGAnimatedNumber 0/0|slope:SVGAnimatedNumber 1/1|tableValues:SVGAnimatedNumberList []/[]|type:SVGAnimatedEnumeration 1/1
def feFuncG=SVGFEFuncGElement|amplitude:SVGAnimatedNumber 1/1|exponent:SVGAnimatedNumber 1/1|intercept:SVGAnimatedNumber 0/0|offset:SVGAnimatedNumber 0/0|slope:SVGAnimatedNumber 1/1|tableValues:SVGAnimatedNumberList []/[]|type:SVGAnimatedEnumeration 1/1
set feFuncB SVGFEFuncBElement=amplitude:SVGAnimatedNumber 1/1|exponent:SVGAnimatedNumber 1/1|intercept:SVGAnimatedNumber 0/0|offset:SVGAnimatedNumber 0/0|slope:SVGAnimatedNumber 1/1|tableValues:SVGAnimatedNumberList []/[]|type:SVGAnimatedEnumeration 1/1
def feFuncB=SVGFEFuncBElement|amplitude:SVGAnimatedNumber 1/1|exponent:SVGAnimatedNumber 1/1|intercept:SVGAnimatedNumber 0/0|offset:SVGAnimatedNumber 0/0|slope:SVGAnimatedNumber 1/1|tableValues:SVGAnimatedNumberList []/[]|type:SVGAnimatedEnumeration 1/1
set feFuncA SVGFEFuncAElement=amplitude:SVGAnimatedNumber 1/1|exponent:SVGAnimatedNumber 1/1|intercept:SVGAnimatedNumber 0/0|offset:SVGAnimatedNumber 0/0|slope:SVGAnimatedNumber 2/2|tableValues:SVGAnimatedNumberList []/[]|type:SVGAnimatedEnumeration 1/1
def feFuncA=SVGFEFuncAElement|amplitude:SVGAnimatedNumber 1/1|exponent:SVGAnimatedNumber 1/1|intercept:SVGAnimatedNumber 0/0|offset:SVGAnimatedNumber 0/0|slope:SVGAnimatedNumber 1/1|tableValues:SVGAnimatedNumberList []/[]|type:SVGAnimatedEnumeration 1/1
set feComposite SVGFECompositeElement=height:SVGAnimatedLength 100%/100%|in1:SVGAnimatedString /|in2:SVGAnimatedString /|k1:SVGAnimatedNumber 0.5/0.5|k2:SVGAnimatedNumber 2/2|k3:SVGAnimatedNumber 0/0|k4:SVGAnimatedNumber 0/0|operator:SVGAnimatedEnumeration 6/6|result:SVGAnimatedString /|width:SVGAnimatedLength 100%/100%|x:SVGAnimatedLength 0%/0%|y:SVGAnimatedLength 0%/0%
def feComposite=SVGFECompositeElement|in1:SVGAnimatedString /|in2:SVGAnimatedString /|k1:SVGAnimatedNumber 0/0|k2:SVGAnimatedNumber 0/0|k3:SVGAnimatedNumber 0/0|k4:SVGAnimatedNumber 0/0|operator:SVGAnimatedEnumeration 1/1|result:SVGAnimatedString /
)_"
R"_(set feConvolveMatrix SVGFEConvolveMatrixElement=bias:SVGAnimatedNumber 0/0|divisor:SVGAnimatedNumber 1/1|edgeMode:SVGAnimatedEnumeration 2/2|height:SVGAnimatedLength 100%/100%|in1:SVGAnimatedString /|kernelMatrix:SVGAnimatedNumberList [1 2 3]/[1 2 3]|kernelUnitLengthX:SVGAnimatedNumber 2/2|kernelUnitLengthY:SVGAnimatedNumber 2/2|orderX:SVGAnimatedInteger 3/3|orderY:SVGAnimatedInteger 5/5|preserveAlpha:SVGAnimatedBoolean true/true|result:SVGAnimatedString /|targetX:SVGAnimatedInteger 1/1|targetY:SVGAnimatedInteger 0/0|width:SVGAnimatedLength 100%/100%|x:SVGAnimatedLength 0%/0%|y:SVGAnimatedLength 0%/0%
def feConvolveMatrix=SVGFEConvolveMatrixElement|bias:SVGAnimatedNumber 0/0|divisor:SVGAnimatedNumber 1/1|edgeMode:SVGAnimatedEnumeration 1/1|in1:SVGAnimatedString /|kernelMatrix:SVGAnimatedNumberList []/[]|kernelUnitLengthX:SVGAnimatedNumber 0/0|kernelUnitLengthY:SVGAnimatedNumber 0/0|orderX:SVGAnimatedInteger 3/3|orderY:SVGAnimatedInteger 3/3|preserveAlpha:SVGAnimatedBoolean false/false|result:SVGAnimatedString /|targetX:SVGAnimatedInteger 0/0|targetY:SVGAnimatedInteger 0/0
set feDiffuseLighting SVGFEDiffuseLightingElement=diffuseConstant:SVGAnimatedNumber 1/1|height:SVGAnimatedLength 100%/100%|in1:SVGAnimatedString /|kernelUnitLengthX:SVGAnimatedNumber 0/0|kernelUnitLengthY:SVGAnimatedNumber 0/0|result:SVGAnimatedString /|surfaceScale:SVGAnimatedNumber 3/3|width:SVGAnimatedLength 100%/100%|x:SVGAnimatedLength 0%/0%|y:SVGAnimatedLength 0%/0%
def feDiffuseLighting=SVGFEDiffuseLightingElement|diffuseConstant:SVGAnimatedNumber 1/1|in1:SVGAnimatedString /|kernelUnitLengthX:SVGAnimatedNumber 0/0|kernelUnitLengthY:SVGAnimatedNumber 0/0|result:SVGAnimatedString /|surfaceScale:SVGAnimatedNumber 1/1
set feDistantLight SVGFEDistantLightElement=azimuth:SVGAnimatedNumber 45/45|elevation:SVGAnimatedNumber 0/0
def feDistantLight=SVGFEDistantLightElement|azimuth:SVGAnimatedNumber 0/0|elevation:SVGAnimatedNumber 0/0
set feDisplacementMap SVGFEDisplacementMapElement=height:SVGAnimatedLength 100%/100%|in1:SVGAnimatedString /|in2:SVGAnimatedString /|result:SVGAnimatedString /|scale:SVGAnimatedNumber 10/10|width:SVGAnimatedLength 100%/100%|x:SVGAnimatedLength 0%/0%|xChannelSelector:SVGAnimatedEnumeration 2/2|y:SVGAnimatedLength 0%/0%|yChannelSelector:SVGAnimatedEnumeration 4/4
def feDisplacementMap=SVGFEDisplacementMapElement|in1:SVGAnimatedString /|in2:SVGAnimatedString /|result:SVGAnimatedString /|scale:SVGAnimatedNumber 0/0|xChannelSelector:SVGAnimatedEnumeration 4/4|yChannelSelector:SVGAnimatedEnumeration 4/4
set feDropShadow SVGFEDropShadowElement=dx:SVGAnimatedNumber 5/5|dy:SVGAnimatedNumber 2/2|height:SVGAnimatedLength 100%/100%|in1:SVGAnimatedString /|result:SVGAnimatedString /|stdDeviationX:SVGAnimatedNumber 1/1|stdDeviationY:SVGAnimatedNumber 2/2|width:SVGAnimatedLength 100%/100%|x:SVGAnimatedLength 0%/0%|y:SVGAnimatedLength 0%/0%
def feDropShadow=SVGFEDropShadowElement|dx:SVGAnimatedNumber 2/2|dy:SVGAnimatedNumber 2/2|in1:SVGAnimatedString /|result:SVGAnimatedString /|stdDeviationX:SVGAnimatedNumber 2/2|stdDeviationY:SVGAnimatedNumber 2/2
set feFlood SVGFEFloodElement=height:SVGAnimatedLength 100%/100%|result:SVGAnimatedString /|width:SVGAnimatedLength 100%/100%|x:SVGAnimatedLength 0%/0%|y:SVGAnimatedLength 0%/0%
def feFlood=SVGFEFloodElement|result:SVGAnimatedString /
set feGaussianBlur SVGFEGaussianBlurElement=height:SVGAnimatedLength 100%/100%|in1:SVGAnimatedString /|result:SVGAnimatedString /|stdDeviationX:SVGAnimatedNumber 3/3|stdDeviationY:SVGAnimatedNumber 3/3|width:SVGAnimatedLength 100%/100%|x:SVGAnimatedLength 0%/0%|y:SVGAnimatedLength 0%/0%
def feGaussianBlur=SVGFEGaussianBlurElement|in1:SVGAnimatedString /|result:SVGAnimatedString /|stdDeviationX:SVGAnimatedNumber 0/0|stdDeviationY:SVGAnimatedNumber 0/0
set feImage SVGFEImageElement=height:SVGAnimatedLength 100%/100%|href:SVGAnimatedString #a/#a|preserveAspectRatio:SVGAnimatedPreserveAspectRatio SVGPreserveAspectRatio/SVGPreserveAspectRatio|result:SVGAnimatedString /|width:SVGAnimatedLength 100%/100%|x:SVGAnimatedLength 0%/0%|y:SVGAnimatedLength 0%/0%
def feImage=SVGFEImageElement|href:SVGAnimatedString /|preserveAspectRatio:SVGAnimatedPreserveAspectRatio SVGPreserveAspectRatio/SVGPreserveAspectRatio|result:SVGAnimatedString /
set feMerge SVGFEMergeElement=height:SVGAnimatedLength 100%/100%|result:SVGAnimatedString /|width:SVGAnimatedLength 100%/100%|x:SVGAnimatedLength 0%/0%|y:SVGAnimatedLength 0%/0%
def feMerge=SVGFEMergeElement|result:SVGAnimatedString /
set feMergeNode SVGFEMergeNodeElement=in1:SVGAnimatedString x/x
def feMergeNode=SVGFEMergeNodeElement|in1:SVGAnimatedString /
set feMorphology SVGFEMorphologyElement=height:SVGAnimatedLength 100%/100%|in1:SVGAnimatedString /|operator:SVGAnimatedEnumeration 2/2|radiusX:SVGAnimatedNumber 4/4|radiusY:SVGAnimatedNumber 5/5|result:SVGAnimatedString /|width:SVGAnimatedLength 100%/100%|x:SVGAnimatedLength 0%/0%|y:SVGAnimatedLength 0%/0%
def feMorphology=SVGFEMorphologyElement|in1:SVGAnimatedString /|operator:SVGAnimatedEnumeration 1/1|radiusX:SVGAnimatedNumber 0/0|radiusY:SVGAnimatedNumber 0/0|result:SVGAnimatedString /
set feOffset SVGFEOffsetElement=dx:SVGAnimatedNumber 1.5/1.5|dy:SVGAnimatedNumber 0/0|height:SVGAnimatedLength 100%/100%|in1:SVGAnimatedString /|result:SVGAnimatedString /|width:SVGAnimatedLength 100%/100%|x:SVGAnimatedLength 0%/0%|y:SVGAnimatedLength 0%/0%
def feOffset=SVGFEOffsetElement|dx:SVGAnimatedNumber 0/0|dy:SVGAnimatedNumber 0/0|in1:SVGAnimatedString /|result:SVGAnimatedString /
set feSpecularLighting SVGFESpecularLightingElement=height:SVGAnimatedLength 100%/100%|in1:SVGAnimatedString /|kernelUnitLengthX:SVGAnimatedNumber 0/0|kernelUnitLengthY:SVGAnimatedNumber 0/0|result:SVGAnimatedString /|specularConstant:SVGAnimatedNumber 1/1|specularExponent:SVGAnimatedNumber 20/20|surfaceScale:SVGAnimatedNumber 1/1|width:SVGAnimatedLength 100%/100%|x:SVGAnimatedLength 0%/0%|y:SVGAnimatedLength 0%/0%
def feSpecularLighting=SVGFESpecularLightingElement|in1:SVGAnimatedString /|kernelUnitLengthX:SVGAnimatedNumber 0/0|kernelUnitLengthY:SVGAnimatedNumber 0/0|result:SVGAnimatedString /|specularConstant:SVGAnimatedNumber 1/1|specularExponent:SVGAnimatedNumber 1/1|surfaceScale:SVGAnimatedNumber 1/1
set fePointLight SVGFEPointLightElement=x:SVGAnimatedNumber 1/1|y:SVGAnimatedNumber 0/0|z:SVGAnimatedNumber 0/0
def fePointLight=SVGFEPointLightElement|z:SVGAnimatedNumber 0/0
set feSpotLight SVGFESpotLightElement=limitingConeAngle:SVGAnimatedNumber 0/0|pointsAtX:SVGAnimatedNumber 3/3|pointsAtY:SVGAnimatedNumber 0/0|pointsAtZ:SVGAnimatedNumber 0/0|specularExponent:SVGAnimatedNumber 1/1|x:SVGAnimatedNumber 0/0|y:SVGAnimatedNumber 0/0|z:SVGAnimatedNumber 0/0
def feSpotLight=SVGFESpotLightElement|limitingConeAngle:SVGAnimatedNumber 0/0|pointsAtX:SVGAnimatedNumber 0/0|pointsAtY:SVGAnimatedNumber 0/0|pointsAtZ:SVGAnimatedNumber 0/0|specularExponent:SVGAnimatedNumber 1/1|z:SVGAnimatedNumber 0/0
set feTile SVGFETileElement=height:SVGAnimatedLength 100%/100%|in1:SVGAnimatedString /|result:SVGAnimatedString /|width:SVGAnimatedLength 100%/100%|x:SVGAnimatedLength 0%/0%|y:SVGAnimatedLength 0%/0%
def feTile=SVGFETileElement|in1:SVGAnimatedString /|result:SVGAnimatedString /
set feTurbulence SVGFETurbulenceElement=baseFrequencyX:SVGAnimatedNumber 0.25/0.25|baseFrequencyY:SVGAnimatedNumber 0.5/0.5|height:SVGAnimatedLength 100%/100%|numOctaves:SVGAnimatedInteger 3/3|result:SVGAnimatedString /|seed:SVGAnimatedNumber 7/7|stitchTiles:SVGAnimatedEnumeration 1/1|type:SVGAnimatedEnumeration 1/1|width:SVGAnimatedLength 100%/100%|x:SVGAnimatedLength 0%/0%|y:SVGAnimatedLength 0%/0%
def feTurbulence=SVGFETurbulenceElement|baseFrequencyX:SVGAnimatedNumber 0/0|baseFrequencyY:SVGAnimatedNumber 0/0|numOctaves:SVGAnimatedInteger 1/1|result:SVGAnimatedString /|seed:SVGAnimatedNumber 0/0|stitchTiles:SVGAnimatedEnumeration 2/2|type:SVGAnimatedEnumeration 2/2
set view SVGViewElement=preserveAspectRatio:SVGAnimatedPreserveAspectRatio SVGPreserveAspectRatio/SVGPreserveAspectRatio|viewBox:SVGAnimatedRect rect/rect
def view=SVGViewElement|preserveAspectRatio:SVGAnimatedPreserveAspectRatio SVGPreserveAspectRatio/SVGPreserveAspectRatio
unknown=SVGElement,SVGElement,SVGElement,SVGElement,SVGElement,SVGSVGElement,SVGElement,SVGForeignObjectElement,SVGElement
html=HTMLUnknownElement HTMLUnknownElement,HTMLUnknownElement HTMLUnknownElement,HTMLDivElement HTMLUnknownElement,HTMLSpanElement HTMLUnknownElement
new=TypeError,TypeError,TypeError
same=true,true,true,false,true
blur=ok 5 3|ok 5 1.5|ok 7 8|TypeError 7 8|TypeError 7 8|TypeError 7 8|ok 2|ok 2|1
pair=3:3,3,3,3|3 4:3,4,3,4|3,4:3,4,3,4|:3,3,0,0|a:3,3,0,0|3 b:3,3,0,0|1 2 3:3,3,0,0|3.7:3,3,3.700000047683716,3.700000047683716|-2:-2,-2,-2,-2|3 , 4:3,4,3,4| 5 :5,5,5,5|ok 5 3|ok 5 4|ok 5 -4|ok 5 0
int=2:2|2.5:1|-1:-1|x:1|1e2:1| 4 :4|+3:3|:1|ok 9|ok 9|ok 0.5|TypeError 0.5
bool=true:true|false:false|TRUE:false|1:false| true:false|:false|false|ok true|true|ok false|[object SVGAnimatedBoolean]|TypeError false|TypeError false
enum=luminosity:16|normal:1|NORMAL:1|x:1|overlay:6|ok luminosity|TypeError luminosity|TypeError luminosity|over:1|in:2|out:3|atop:4|xor:5|arithmetic:6|lighter:0|TypeError lighter|ok xor
str=ok zz|ok 5|ok |ok 3|ok #b
list=9 1 2|9 1 2 4
)_";

// Different: numbers as text have all digits, a character outside of the BMP counts once (XPath 1.0, 4.2), sets without an order come in that of the document; our XML parser drops instructions and has CDATA as text
constexpr const char* k_xpath = R"_(<!doctype html><html lang=en><head><meta charset=utf-8><title>T</title></head><body><div id=a class="x y"><p id=p1>One <b>two</b></p><p id=p2 title=t>Three<!--c--></p><svg id=sv viewBox="0 0 1 1"><g id=gg /></svg></div><ul id=u><li>1</li><li class=k>2</li><li>3</li><li>x</li></ul><a id=l href="/q?a=1">  Link   text </a>
<script>var lines = [], said = l => lines.push(...String(l).split('\n'))</script>
<script>
const D=document,show=n=>n===null?'null':n.nodeType===2?'@'+n.name:n.nodeType===3?'"'+n.data.trim()+'"':n.nodeType===9?'doc':n.nodeType===8?'<!'+n.data:n.localName+(n.id?'#'+n.id:'');
const ev=(x,c=D,r=null,t=0)=>{try{const v=D.evaluate(x,c,r,t);switch(v.resultType){case 1:return 'n:'+v.numberValue;case 2:return 's:'+v.stringValue;case 3:return 'b:'+v.booleanValue;case 4:case 5:{const o=[];for(let n;(n=v.iterateNext());)o.push(show(n));return v.resultType+':'+o.join(' ')}case 6:case 7:{const o=[];for(let i=0;i<v.snapshotLength;i++)o.push(show(v.snapshotItem(i)));return v.resultType+':'+o.join(' ')}default:return v.resultType+':'+show(v.singleNodeValue)}}catch(e){return e.name}};
const $=i=>D.getElementById(i),out=[];
for(const x of ['//li','//LI','//li[2]','//li[last()]','//li[position()<3]','//li[.=2]','//li[@class]','//li[@class="k"]/preceding-sibling::*','//li[2]/following-sibling::li[1]','//*[@id="p1"]/b/text()','//p[contains(.,"two")]','id("p1 p2")','id("u")/li[3]','/html/body/div/p[2]/@title','//@id','//comment()','count(//li)','sum(//li[position()<4])','sum(//li)','string(//a)','normalize-space(//a)','//a[normalize-space()="Link text"]','//a[starts-with(@href,"/q")]',
'1+2*3','7 mod 3','-7 mod 3','1 div 0','-1 div 0','0 div 0','1 - -1','"a"="a"','1=1.0','"1"=1','true()="x"','not(//zz)','//li=2','//li!=2','//li>2','3>//li','concat("a",1,true())','substring("12345",2,3)','substring("12345",1.5,2.6)','substring("12345",0 div 0,3)','substring("12345",-42,1 div 0)','substring-before("1999/04","/")','substring-after("1999/04","/")','translate("bar","abc","AB")','string-length("añ😀")','round(-2.5)','round(2.5)','floor(-1.5)','ceiling(1.2)','string(1000000000000000000000000)','string(0.0000001)','string(-0)','string(1 div 3)','number("  12 ")','number("1e3")','number("+1")','boolean("")','boolean(0)','name(//p)','local-name(//@title)','namespace-uri(//p)','namespace-uri(//svg)',
'//svg','//*[local-name()="svg"]','//*[name()="g"]','//s:svg','//s:g/@id','//ul|//a|//p','(//li)[2]','//li[1]|//li[3]','//li[lang("en")]','//li[2]/ancestor::*','//li[2]/ancestor::*[1]','//li[2]/ancestor-or-self::*[last()]','//li[2]/preceding::p[1]','//p/following::li[1]','//b/..','//b/../..','.//b','/','//div/*/*','//div//node()','//div/descendant::text()','//div/child::node()[2]','//p[2]/self::p','//p[@title and @id]','//p[@title or @id]','//*[@*[.="t"]]','//li[position()=2 or position()=4]','//li[position() mod 2 = 0]','//processing-instruction()','//div[p]','//div[count(p)=2]/p[last()]','//li[not(@class)]','//li[number(.)>1]',' //li [ 2 ] ',"//a[@href='/q?a=1']",'//*[@id="u"]//li[1]','//body//li[1]','/descendant::li[1]','//li[1.5]','//li["a"]','//li[""]','//div/p/@*','//@*[name()="class"]','//a/text()',
'//','//li[','li]','','1+','foo()','count(1)','count()','@','//li/','"abc','//x:y','bogus::a','child::*','..','div div div','* * 2','//li[2]/namespace::*','3 or 0','0 or 0 and 1','2 = 2 = 1','1 < 2 < 3','5 - 3 - 1','8 div 2 div 2','//p/@title/..','//@title/following::li[1]','//text()[.="3"]','string(//zz)','number(//zz)','//li[2]/..//li','descendant-or-self::ul/li','string(true())','string(12.50)','.5+.5','1.'])out.push(x+' => '+ev(x,D,p=>p==='s'?'http://www.w3.org/2000/svg':null));
for(const [x,c,t] of [['li',$('u'),0],['li[2]',$('u'),9],['li',$('u'),8],['li',$('u'),7],['li',$('u'),6],['li',$('u'),5],['li',$('u'),4],['li',$('u'),1],['li',$('u'),2],['li',$('u'),3],['1',D,4],['1',D,9],['1',D,2],['"x"',D,1],['li',$('u'),10],['//li',$('p1'),7],['zz',$('u'),9],['.',$('p1').firstChild,9],['..',$('p1').getAttributeNode('id'),9]])out.push(x+' t'+t+' => '+ev(x,c,null,t));
const er=f=>{try{return String(f())}catch(e){return e.name}};
const X=new DOMParser().parseFromString('<r xmlns:n="urn:n"><A/><a/><n:b i="1"/><d xmlns="urn:d"/><?pi x?><![CDATA[cd]]></r>','text/xml');
for(const x of ['//A','//a','//n:b','//n:*','//d','//*[local-name()="d"]','//processing-instruction()','//processing-instruction("pi")','//processing-instruction("q")','string(/r)','//n:b/@i','name(//n:b)','//r/text()','count(//@*)','count(/r/namespace::*)'])out.push('X '+x+' => '+(()=>{try{const v=X.evaluate(x,X,X.createNSResolver(X.documentElement),0);if(v.resultType<4)return v.resultType===1?v.numberValue:v.stringValue;const o=[];for(let n;(n=v.iterateNext());)o.push(n.nodeName);return o.join(' ')}catch(e){return e.name}})());
const loose=D.createElement('div');loose.innerHTML='<i>1</i><i>2</i>';out.push('loose '+ev('//i',loose)+' '+ev('i[2]',loose)+' '+ev('/*',loose)+' '+ev('/',loose));
const r1=D.evaluate('//li',D,null,0),r2=D.evaluate('//li',D,null,7);
out.push('api '+[er(()=>r1.snapshotLength),er(()=>r1.numberValue),er(()=>r2.iterateNext()),er(()=>r2.snapshotItem(99)),er(()=>r2.singleNodeValue),r2.invalidIteratorState,er(()=>D.evaluate('1')),er(()=>D.evaluate('1',null)),er(()=>D.evaluate('1',D).numberValue),er(()=>new XPathResult),er(()=>new XPathExpression),er(()=>new XPathEvaluator().evaluate('1',D).numberValue),er(()=>D.createExpression('//li').evaluate(D,7).snapshotLength),er(()=>D.createNSResolver(D)===D),XPathResult.FIRST_ORDERED_NODE_TYPE,r1+'',D.evaluate.length,D.createExpression.length,Object.keys(r1).length,er(()=>D.evaluate('//x:y',D,{lookupNamespaceURI(){return 'u'}}).resultType),typeof XPathNSResolver]);
r1.iterateNext();$('u').append(D.createElement('li'));out.push('changed '+[r1.invalidIteratorState,er(()=>r1.iterateNext()),r2.invalidIteratorState,r2.snapshotLength]);
const inv=f=>{const r=D.evaluate('//li',D,null,4);f();return r.invalidIteratorState};out.push('invalid '+[inv(()=>$('p1').title='q'),inv(()=>$('p1').title='q'),inv(()=>$('p1').firstChild.data='z'),inv(()=>$('p1').className),inv(()=>D.createElement('i').append('x')),inv(()=>loose.append('x')),inv(()=>$('p1').innerHTML='<b>1</b>'),inv(()=>$('p1').firstChild.remove()),inv(()=>$('p1').style.color='red'),inv(()=>$('p1').removeAttribute('title')),inv(()=>$('p1').removeAttribute('title'))]);
for(const l of out)said(l);
</script>)_";
constexpr const char* k_xpath_lines = R"_(//li => 4:li li li li
//LI => 4:li li li li
//li[2] => 4:li
//li[last()] => 4:li
//li[position()<3] => 4:li li
//li[.=2] => 4:li
//li[@class] => 4:li
//li[@class="k"]/preceding-sibling::* => 4:li
//li[2]/following-sibling::li[1] => 4:li
//*[@id="p1"]/b/text() => 4:"two"
//p[contains(.,"two")] => 4:p#p1
id("p1 p2") => 4:p#p1 p#p2
id("u")/li[3] => 4:li
/html/body/div/p[2]/@title => 4:@title
//@id => 4:@id @id @id @id @id @id @id
//comment() => 4:<!c
count(//li) => n:4
sum(//li[position()<4]) => n:6
sum(//li) => n:NaN
string(//a) => s:  Link   text 
normalize-space(//a) => s:Link text
//a[normalize-space()="Link text"] => 4:a#l
//a[starts-with(@href,"/q")] => 4:a#l
1+2*3 => n:7
7 mod 3 => n:1
-7 mod 3 => n:-1
1 div 0 => n:Infinity
-1 div 0 => n:-Infinity
0 div 0 => n:NaN
1 - -1 => n:2
"a"="a" => b:true
1=1.0 => b:true
"1"=1 => b:true
true()="x" => b:true
not(//zz) => b:true
//li=2 => b:true
//li!=2 => b:true
//li>2 => b:true
3>//li => b:true
concat("a",1,true()) => s:a1true
substring("12345",2,3) => s:234
substring("12345",1.5,2.6) => s:234
substring("12345",0 div 0,3) => s:
substring("12345",-42,1 div 0) => s:12345
substring-before("1999/04","/") => s:1999
substring-after("1999/04","/") => s:04
translate("bar","abc","AB") => s:BAr
string-length("añ😀") => n:3
round(-2.5) => n:-2
round(2.5) => n:3
floor(-1.5) => n:-2
ceiling(1.2) => n:2
string(1000000000000000000000000) => s:1000000000000000000000000
string(0.0000001) => s:0.0000001
string(-0) => s:0
string(1 div 3) => s:0.3333333333333333
number("  12 ") => n:12
number("1e3") => n:NaN
number("+1") => n:NaN
boolean("") => b:false
boolean(0) => b:false
name(//p) => s:p
local-name(//@title) => s:title
namespace-uri(//p) => s:http://www.w3.org/1999/xhtml
namespace-uri(//svg) => s:
//svg => 4:
//*[local-name()="svg"] => 4:svg#sv
//*[name()="g"] => 4:g#gg
//s:svg => 4:svg#sv
//s:g/@id => 4:@id
//ul|//a|//p => 4:p#p1 p#p2 ul#u a#l
(//li)[2] => 4:li
//li[1]|//li[3] => 4:li li
//li[lang("en")] => 4:
//li[2]/ancestor::* => 4:html body ul#u
//li[2]/ancestor::*[1] => 4:ul#u
//li[2]/ancestor-or-self::*[last()] => 4:html
//li[2]/preceding::p[1] => 4:p#p2
//p/following::li[1] => 4:li
//b/.. => 4:p#p1
//b/../.. => 4:div#a
.//b => 4:b
/ => 4:doc
//div/*/* => 4:b g#gg
//div//node() => 4:p#p1 "One" b "two" p#p2 "Three" <!c svg#sv g#gg
//div/descendant::text() => 4:"One" "two" "Three"
//div/child::node()[2] => 4:p#p2
//p[2]/self::p => 4:p#p2
//p[@title and @id] => 4:p#p2
//p[@title or @id] => 4:p#p1 p#p2
//*[@*[.="t"]] => 4:p#p2
//li[position()=2 or position()=4] => 4:li li
//li[position() mod 2 = 0] => 4:li li
//processing-instruction() => 4:
//div[p] => 4:div#a
//div[count(p)=2]/p[last()] => 4:p#p2
//li[not(@class)] => 4:li li li
//li[number(.)>1] => 4:li li
 //li [ 2 ]  => 4:li
//a[@href='/q?a=1'] => 4:a#l
//*[@id="u"]//li[1] => 4:li
//body//li[1] => 4:li
/descendant::li[1] => 4:li
//li[1.5] => 4:
//li["a"] => 4:li li li li
//li[""] => 4:
//div/p/@* => 4:@id @id @title
//@*[name()="class"] => 4:@class @class
//a/text() => 4:"Link   text"
// => SyntaxError
//li[ => SyntaxError
li] => SyntaxError
 => SyntaxError
1+ => SyntaxError
foo() => SyntaxError
count(1) => SyntaxError
count() => SyntaxError
@ => SyntaxError
//li/ => SyntaxError
"abc => SyntaxError
//x:y => NamespaceError
bogus::a => SyntaxError
child::* => 4:html
.. => 4:
div div div => n:NaN
* * 2 => n:NaN
//li[2]/namespace::* => 4:
3 or 0 => b:true
0 or 0 and 1 => b:false
2 = 2 = 1 => b:true
1 < 2 < 3 => b:true
5 - 3 - 1 => n:1
8 div 2 div 2 => n:2
//p/@title/.. => 4:p#p2
//@title/following::li[1] => 4:li
//text()[.="3"] => 4:"3"
string(//zz) => s:
number(//zz) => n:NaN
//li[2]/..//li => 4:li li li li
descendant-or-self::ul/li => 4:li li li li
string(true()) => s:true
string(12.50) => s:12.5
.5+.5 => n:1
1. => n:1
li t0 => 4:li li li li
li[2] t9 => 9:li
li t8 => 8:li
li t7 => 7:li li li li
li t6 => 6:li li li li
li t5 => 5:li li li li
li t4 => 4:li li li li
li t1 => n:1
li t2 => s:1
li t3 => b:true
1 t4 => TypeError
1 t9 => TypeError
1 t2 => s:1
"x" t1 => n:NaN
li t10 => 4:li li li li
//li t7 => 7:li li li li
zz t9 => 9:null
. t9 => 9:"One"
.. t9 => 9:p#p1
X //A => A
X //a => a
X //n:b => n:b
X //n:* => n:b
X //d => 
X //*[local-name()="d"] => d
X //processing-instruction() => 
X //processing-instruction("pi") => 
X //processing-instruction("q") => 
X string(/r) => cd
X //n:b/@i => i
X name(//n:b) => n:b
X //r/text() => #text
X count(//@*) => 1
X count(/r/namespace::*) => 0
loose 4:i i 4:i 4:i i 4:div
api TypeError,TypeError,TypeError,null,TypeError,false,TypeError,TypeError,1,TypeError,TypeError,1,4,true,9,[object XPathResult],2,1,0,4,undefined
changed true,InvalidStateError,false,4
invalid true,true,true,false,true,true,true,true,false,true,false
)_";

// Different: another key than "type" is a SyntaxError (HTML 8.1.6.7.3)
constexpr const char* k_modules = R"_(<!doctype html><script>var lines = [], said = l => lines.push(...String(l).split('\n'))</script>
<script type=module>
const out={push:l=>said(l)},u=(t,m)=>URL.createObjectURL(new Blob([t],{type:m||'text/javascript'})),t=async(n,f)=>{try{out.push(n+' => '+await f())}catch(e){out.push(n+' => '+e.name)}};
const js=u('{"a":[1,2]}','application/json'),cs=u('p{color:red}','text/css');
await t('json',async()=>{const m=await import(js,{with:{type:'json'}});return JSON.stringify(m.default)+Object.keys(m)+(m===await import(js,{with:{type:'json'}}))});
await t('bad json',()=>import(u('{x','application/json'),{with:{type:'json'}}));
await t('css',async()=>{const m=await import(cs,{with:{type:'css'}});return [m.default instanceof CSSStyleSheet,m.default.cssRules[0].cssText,Object.keys(m),(document.adoptedStyleSheets=[m.default]).length]});
await t('type',()=>import(js,{with:{type:'foo'}}));await t('key',()=>import(js,{with:{foo:'json'}}));
await t('static json',async()=>{const m=await import(u('import d from "'+js+'" with {type:"json"}; export default d.a[1]'));return m.default});
const c=u('export let n=0; export const up=()=>++n; globalThis.runs=(globalThis.runs||0)+1');
await t('live',async()=>{const m=await import(u(`import {n,up} from "${c}"; import * as s from "${c}"; export {n as r, up, s}; export const k=typeof s`));m.up();return [m.r,m.s.n,(await import(c)).n,runs,Object.keys(m),Object.isExtensible(m),m[Symbol.toStringTag]]});
await t('ns set',async()=>{'use strict';(await import(c)).n=3});
await t('import set',()=>import(u(`import {n} from "${c}"; n=1`)));
await t('missing export',()=>import(u(`import {zz} from "${c}"`)));
const bad=u('throw globalThis.badRuns=(globalThis.badRuns||0)+1');
await t('throws',async()=>{const r=[];for(let i=0;i<2;i++)await import(bad).catch(e=>r.push(e));return r+' '+badRuns});
const syn=u('let a; let a;');await t('syntax same error',async()=>{const r=[];for(let i=0;i<2;i++)await import(syn).catch(e=>r.push(e));return [r[0].name,r[0]===r[1]]});
await t('tla',async()=>{const a=u('await 0; globalThis.ord=["a"]'),b=u('import "'+a+'"; ord.push("b"); export default ord');return (await import(u(`import "${a}"; import d from "${b}"; export default d.concat("c")`))).default});
await t('meta',async()=>[import.meta.url===document.baseURI,import.meta.resolve('x/../y')===undefined]);
await t('meta2',async()=>[import.meta.resolve('./y.js')===new URL('./y.js',document.baseURI).href,Object.keys(import.meta),Object.getPrototypeOf(import.meta),typeof import.meta.resolve]);
await t('job',async()=>{const r=[],p=import(u('globalThis.seen=1')).then(()=>r.push('done'));r.push(globalThis.seen);await p;return r+seen});
await t('hoist',async()=>(await import(u('export default f(); function f(){return this===undefined&&typeof g} class g{}'))).default);
await t('dup',()=>import(u('export const a=1; export {a}')));await t('with in strict',()=>import(u('with({}){}')));
await t('arguments',async()=>(await import(u('export default [typeof arguments, typeof module, typeof exports, typeof require, typeof __filename, this]'))).default.map(String));
</script>)_";
constexpr const char* k_modules_lines = R"_(json => {"a":[1,2]}defaulttrue
bad json => SyntaxError
css => true,p { color: red; },default,1
type => TypeError
key => SyntaxError
static json => 2
live => 1,1,1,1,k,r,s,up,false,Module
ns set => TypeError
import set => TypeError
missing export => SyntaxError
throws => 1,1 1
syntax same error => SyntaxError,true
tla => a,b,c
meta => TypeError
meta2 => true,url,resolve,,function
job => ,done1
hoist => ReferenceError
dup => SyntaxError
with in strict => SyntaxError
arguments => undefined,undefined,undefined,undefined,undefined,undefined
)_";

// Different: removeRange() of another range throws, and an element that is wholly inside is contained (Selection API)
constexpr const char* k_selection = R"_(<!doctype html><body><p id=p>one two</p><p id=q>three<b id=b>four</b></p><iframe id=f srcdoc="<p id=x>frame</p>"></iframe><div id=h></div>
<script>var lines = [], said = l => lines.push(...String(l).split('\n'))</script>
<script>onload=async()=>{const $=i=>document.getElementById(i),s=getSelection(),out=[],n=x=>x?x.nodeType===3?'"'+x.data+'"':x.id||x.nodeName:'null',S=()=>[n(s.anchorNode)+s.anchorOffset,n(s.focusNode)+s.focusOffset,s.type,s.rangeCount,s.isCollapsed,s.direction,JSON.stringify(String(s))].join(' '),t=(k,f)=>{let r;try{r=f()}catch(e){r='!'+e.name+': '+e.message}out.push(k+' => '+r)},P=$('p').firstChild,Q=$('q').firstChild,B=$('b').firstChild;
const R=(a,i,c,j)=>{const r=document.createRange();r.setStart(a,i);r.setEnd(c,j);return r};let evs=[];document.addEventListener('selectionchange',e=>evs.push(e.bubbles+''+e.cancelable+n(e.target)+S()));const wait=()=>new Promise(r=>setTimeout(r,60));
t('start',S);t('same',()=>[s===document.getSelection(),s===getSelection(),Object.keys(s)]);
await wait();evs=[];const r1=R(P,1,P,5);t('add',()=>{s.addRange(r1);return S()+(s.getRangeAt(0)===r1)});t('add2',()=>{s.addRange(R(Q,0,Q,2));return S()});await wait();t('events',()=>evs.join('|'));
t('live',()=>{r1.setEnd(Q,3);return S()});t('remove other',()=>s.removeRange(R(P,0,P,1)));t('remove',()=>{s.removeRange(r1);return S()});
t('add detached',()=>{const d=document.createElement('div');s.addRange(R(d,0,d,0));return S()});
t('back',()=>{s.setBaseAndExtent(Q,2,P,1);return S()});t('extend',()=>{s.extend(Q,4);return S()});t('extend2',()=>{s.extend(P);return S()});
t('base',()=>[n(s.baseNode),s.baseOffset,n(s.extentNode),s.extentOffset]);
t('collapse',()=>{s.collapse(P,3);return S()});t('collapse null',()=>{s.collapse(null);return S()});t('toStart none',()=>s.collapseToStart());t('toEnd none',()=>s.collapseToEnd());t('extend none',()=>s.extend(P,1));
t('index',()=>s.getRangeAt(0));t('collapse range',()=>s.collapse(P,99));t('sbe range',()=>s.setBaseAndExtent(P,0,P,99));t('sbe args',()=>s.setBaseAndExtent(P,0));t('collapse type',()=>s.collapse({},0));t('addRange type',()=>s.addRange({}));t('addRange none',()=>s.addRange());t('removeRange type',()=>s.removeRange(null));t('extend type',()=>s.extend(null));
t('doctype',()=>s.collapse(document.doctype,0));t('doctype2',()=>s.selectAllChildren(document.doctype));
t('all',()=>{s.selectAllChildren($('q'));return S()});t('contains',()=>[s.containsNode(Q),s.containsNode(B),s.containsNode($('b')),s.containsNode($('q')),s.containsNode($('q'),true),s.containsNode(P,true)]);
t('partly',()=>{s.setBaseAndExtent(Q,1,B,2);return [s.containsNode(Q),s.containsNode(Q,true),s.containsNode(B),s.containsNode($('b'),true),s.containsNode($('b'))]});
t('toEnd',()=>{const r=s.getRangeAt(0);s.collapseToEnd();return S()+(s.getRangeAt(0)===r)+r.toString()});
t('delete',()=>{s.setBaseAndExtent(P,0,P,4);s.deleteFromDocument();return S()+$('p').textContent});
t('removed node',()=>{s.setBaseAndExtent(Q,1,B,2);$('b').remove();const r=S();$('q').append($('b'));return r});
t('removed all',()=>{s.collapse(P,1);const p=$('p');p.remove();const r=S();$('q').before(p);return r});
t('other doc',()=>{s.collapse(P,1);const d=document.implementation.createHTMLDocument('');s.collapse(d.body,0);return S()});
t('other doc range',()=>{const d=document.implementation.createHTMLDocument('');const r=d.createRange();s.addRange(r);return S()+d.getSelection()+d.defaultView});
t('detached node',()=>{s.collapse(P,1);s.collapse(document.createElement('i'),0);return S()});
t('range moved',()=>{s.removeAllRanges();const r=R(P,0,P,1);s.addRange(r);const d=document.createElement('div');r.setStart(d,0);return S()+(r.startContainer===d)});
t('frame',()=>{const w=$('f').contentWindow,x=w.document.getElementById('x').firstChild,z=w.getSelection();s.collapse(P,2);z.selectAllChildren(w.document.body);return [z===s,w.document.getSelection()===z,z instanceof w.Selection,z+'',S(),z.anchorNode===w.document.body]});
t('ctor',()=>new Selection);t('tag',()=>Object.prototype.toString.call(s)+Object.getOwnPropertyNames(Selection.prototype).filter(k=>k!=='modify').sort());
t('lengths',()=>['addRange','collapse','extend','setBaseAndExtent','containsNode','getRangeAt'].map(k=>s[k].length));
t('shadow',()=>{const r=$('h').attachShadow({mode:'open'});r.innerHTML='<i>shadow</i>';s.collapse(P,0);s.setBaseAndExtent(r.firstChild.firstChild,1,r.firstChild.firstChild,3);return S()+(s.getComposedRanges?s.getComposedRanges({shadowRoots:[r]}).map(c=>n(c.startContainer)+c.startOffset+n(c.endContainer)+c.endOffset):'')});
t('pos',()=>{s.setPosition(P,1);return S()});evs=[];s.collapse(P,1);await wait();t('no change',()=>evs.length);s.empty();await wait();t('empty',()=>evs.length+S());s.removeAllRanges();await wait();t('empty again',()=>evs.length);
t('insert',()=>{P.data='one two';s.setBaseAndExtent(P,2,P,5);P.insertData(0,'xx');const a=S();P.splitText(4);const b=S();$('p').normalize();return a+' / '+b+' / '+S()});
for(const l of out)said(l)}</script>)_";
constexpr const char* k_selection_lines = R"_(start => null0 null0 None 0 true none ""
same => true,true,
add => "one two"1 "one two"5 Range 1 false forward "ne t"true
add2 => "one two"1 "one two"5 Range 1 false forward "ne t"
events => falsefalse#document"one two"1 "one two"5 Range 1 false forward "ne t"
live => "one two"1 "three"3 Range 1 false forward "ne two\n\nthr"
remove other => !NotFoundError: Failed to execute 'removeRange' on 'Selection': The range is not that of the selection.
remove => null0 null0 None 0 true none ""
add detached => null0 null0 None 0 true none ""
back => "three"2 "one two"1 Range 1 false backward "ne two\n\nth"
extend => "three"2 "three"4 Range 1 false forward "re"
extend2 => "three"2 "one two"0 Range 1 false backward "one two\n\nth"
base => "three",2,"one two",0
collapse => "one two"3 "one two"3 Caret 1 true forward ""
collapse null => null0 null0 None 0 true none ""
toStart none => !InvalidStateError: Failed to execute 'collapseToStart' on 'Selection': there is no selection.
toEnd none => !InvalidStateError: Failed to execute 'collapseToEnd' on 'Selection': there is no selection.
extend none => !InvalidStateError: Failed to execute 'extend' on 'Selection': This Selection object doesn't have any Ranges.
index => !IndexSizeError: Failed to execute 'getRangeAt' on 'Selection': 0 is not a valid index.
collapse range => !IndexSizeError: Failed to execute 'collapse' on 'Selection': The offset 99 is larger than the node's length (7).
sbe range => !IndexSizeError: Failed to execute 'setBaseAndExtent' on 'Selection': The offset 99 is larger than the node's length (7).
sbe args => !TypeError: Failed to execute 'setBaseAndExtent' on 'Selection': 4 arguments required, but only 2 present.
collapse type => !TypeError: Failed to execute 'collapse' on 'Selection': parameter 1 is not of type 'Node'.
addRange type => !TypeError: Failed to execute 'addRange' on 'Selection': parameter 1 is not of type 'Range'.
addRange none => !TypeError: Failed to execute 'addRange' on 'Selection': 1 argument required, but only 0 present.
removeRange type => !TypeError: Failed to execute 'removeRange' on 'Selection': parameter 1 is not of type 'Range'.
extend type => !TypeError: Failed to execute 'extend' on 'Selection': parameter 1 is not of type 'Node'.
doctype => !InvalidNodeTypeError: Failed to execute 'collapse' on 'Selection': The node provided is of type 'html'.
doctype2 => !InvalidNodeTypeError: Failed to execute 'selectAllChildren' on 'Selection': The node provided is of type 'html'.
all => q0 q2 Range 1 false forward "threefour"
contains => true,true,true,false,true,false
partly => true,true,true,true,false
toEnd => "four"2 "four"2 Caret 1 true forward ""falsehreefo
delete => "two"0 "two"0 Caret 1 true forward ""two
removed node => "three"1 q1 Range 1 false forward "hree"
removed all => BODY0 BODY0 Caret 1 true forward ""
other doc => "two"1 "two"1 Caret 1 true forward ""
other doc range => "two"1 "two"1 Caret 1 true forward ""nullnull
detached node => "two"1 "two"1 Caret 1 true forward ""
range moved => null0 null0 None 0 true none ""true
frame => false,true,true,frame,"two"2 "two"2 Caret 1 true forward "",true
ctor => !TypeError: Failed to construct 'Selection': Illegal constructor
tag => [object Selection]addRange,anchorNode,anchorOffset,baseNode,baseOffset,collapse,collapseToEnd,collapseToStart,constructor,containsNode,deleteFromDocument,direction,empty,extend,extentNode,extentOffset,focusNode,focusOffset,getComposedRanges,getRangeAt,isCollapsed,rangeCount,removeAllRanges,removeRange,selectAllChildren,setBaseAndExtent,setPosition,toString,type
lengths => 1,1,1,4,1,1
shadow => "shadow"1 "shadow"3 Range 1 false forward "ha""shadow"1"shadow"3
pos => "two"1 "two"1 Caret 1 true forward ""
no change => 1
empty => 2null0 null0 None 0 true none ""
empty again => 2
insert => "xxone two"4 "xxone two"7 Range 1 false forward "e t" / "xxon"4 "e two"3 Range 1 false forward "e t" / "xxone two"4 "xxone two"7 Range 1 false forward "e t"
)_";

// HTML 4.13.4: names of custom elements
constexpr const char* k_element_names = R"_(<!doctype html><body><script>var lines = [], r = customElements;
(async () => { const a = r.whenDefined('x-a'); class A extends HTMLElement {} lines.push('same ' + (a === r.whenDefined('x-a'))); r.define('x-a', A); lines.push('defined ' + [await a === A, r.get('x-a') === A, r.get('X-A')]);
for (const name of ['1', 'X-A', 'a', 'font-face']) lines.push(name + ' ' + await Promise.race([r.whenDefined(name).catch(e => e.name), new Promise(s => setTimeout(s, 50, 'open'))])); })();</script>)_";
constexpr const char* k_element_names_lines = R"_(same true
defined true,true,
1 SyntaxError
X-A SyntaxError
a SyntaxError
font-face SyntaxError
)_";

// What scripts select is shown and can be copied, and they hear of what the user selects
void test_selection_and_browser() {
    Browser b(400, 300, true);
    b.load_html("<!doctype html><p id=p>one <b>two</b> six</p><script>var n = 0; document.addEventListener('selectionchange', () => ++n)</script><p id=q>three\n four<br>five</p><table id=t><tr><td>a<td>b<tr><td>c</table><pre id=e>x\n  y</pre>", Url::parse("https://interfaces.test/"));
    const auto run = [&](const std::string& code) {
        std::string out;
        b.js_engine().eval(code, &out);
        b.tick_frame(true, 0.016f);
        b.update();
        return out;
    };
    struct Case { const char *code, *text; };
    static const Case cases[] = {
        {"s.setBaseAndExtent(p.firstChild, 1, q.firstChild, 2)", "ne two six\n\nth"}, {"s.setBaseAndExtent(q.firstChild, 2, p.firstChild, 4)", "two six\n\nth"},
        {"s.setBaseAndExtent(p.firstChild, 0, p.firstChild, 4)", "one "}, {"s.setBaseAndExtent(p.firstChild, 3, p.lastChild, 2)", " two s"}, {"s.selectAllChildren(q)", "three four\nfive"},
        {"s.selectAllChildren(t)", "a\tb\nc"}, {"s.selectAllChildren(e)", "x\n  y"}, {"s.setBaseAndExtent(p, 1, p, 2)", "two"}, {"s.collapse(p, 1)", ""},
    };
    for (const Case& c : cases) {
        const std::string text = run(std::string("var s = getSelection(); ") + c.code + "; String(s)"), shown = b.selected_text();
        CHECK(text == c.text);
        CHECK(shown == c.text);
        if (text != c.text || shown != c.text) std::fprintf(stderr, "  %s: [%s] [%s]\n", c.code, text.c_str(), shown.c_str());
    }
    run("s.selectAllChildren(p)");
    run("s.removeAllRanges(); n = 0");
    CHECK(b.selected_text().empty());
    Node* text = b.document()->get_element_by_id("p")->children[0].get();
    run("n = 0");
    b.js_engine().set_selection(text, 3, text, 1);
    CHECK(run("[n, s.direction, s, s.anchorNode === p.firstChild, s.anchorOffset].join()") == "1,backward,ne,true,3");
    b.js_engine().clear_selection();
    CHECK(run("[n, s.rangeCount].join()") == "2,0");
}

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
    compare_lines("filters", k_filters, k_filters_lines); // Filter Effects Module
    compare_lines("xpath", k_xpath, k_xpath_lines); // XPath 1.0 and DOM 8
    compare_lines("modules", k_modules, k_modules_lines); // Modules, JSON and CSS as modules
    compare_lines("element names", k_element_names, k_element_names_lines);
    compare_lines("selection", k_selection, k_selection_lines); // Selection API
    test_selection_and_browser();
}
