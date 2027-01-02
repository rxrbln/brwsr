// How functions, shadows, colors and plain zeros are written in declared values. Chromium departs from CSS Values 4, 10.12
// in lengths below the line of a calculation, and writes conic gradients and atan2() longer
var out = [];
{
  const e = document.body.appendChild(document.createElement('div'));
  const declared = {
'color':['color(srgb calc(0.5 + 0.1) 0 0)','lab(calc(50 + 1) 0 0)','oklch(calc(0.5) 0.1 calc(1turn / 4))','lch(calc(10% + 20%) 10 90deg / calc(0.25 * 2))','color(display-p3 1 0 0 / 50%)','oklab(50% 0 0)','lab(none 0 0)','color-mix(in srgb, red calc(10% + 20%), blue)','rgb(from red calc(r / 2) g b)','color(srgb 10% 20% 30%)'],
'-webkit-box-shadow':['1px 1px color(srgb calc(0.5 + .1) 0 0)'],
'transform':['translate(0)','translate(0,0)','translate3d(0,0,0)','translate3d(0, 10px, 0)','translateX(0) translateY(0) translateZ(0)','rotate(0)','rotate(.5turn)','rotate(1rad)','rotateX(0) rotateY(0) rotateZ(0)','rotate3d(0,0,1,0)','skew(0)','skew(0, 0)','skewX(0)','scale(1,1)','scale(50%)','scale3d(1,1,1)','matrix(1,0,0,1,0,0)','perspective(0)','perspective(none)','TRANSLATE(1PX)','translate( 1px , 2px )','translate(1px)translate(2px)','none'],
'filter':['hue-rotate(0)','hue-rotate(1turn)','brightness(50%)','blur()','contrast(0)','opacity(50%) grayscale(1)','url(#a) blur(0)','saturate(200%)','sepia()'],
'backdrop-filter':['blur(0)'],
'clip-path':['inset(0)','inset(0 0 0 0)','inset(0 round 0)','circle(0)','circle(50%)','ellipse(0 0)','polygon(0 0, 100% 0, 0 100%)','inset(1px 2px 1px 2px)','circle(closest-side at 50% 50%)'],
'translate':['0','0 0','10px 0','0 0 0','none','1px 2px 0'],'rotate':['0deg','0','x 0deg','0 0 1 0deg','z 10deg'],'scale':['1','1 1','1 1 1','50%','2 2 1'],
'perspective':['0','none'],'perspective-origin':['0 0','center','left','top left'],'transform-origin':['0 0','center','left','top left','0 0 0','50% 50% 0'],
'background-image':['linear-gradient(0deg, red 0, blue)','linear-gradient(red 0,blue 100%)','radial-gradient(circle at 0 0, red, blue)','radial-gradient(0 0, red, blue)','conic-gradient(from 0deg, red 0 10%, blue)','linear-gradient(to right, red, blue)'],
'transition':['all 0s','opacity 1s','transform .3s ease-in-out 0s','none','all 1s ease 0s, width 2s','opacity 1s allow-discrete'],
'animation-timing-function':['cubic-bezier(.1,.2,.3,1)','steps(2)','linear(0, .5 50%, 1)'],
'clip':['rect(0,0,0,0)','rect(0 0 0 0)','rect(1px, auto, 0, 0)','auto'],
'grid-template-columns':['minmax(0,1fr)','repeat(2, minmax(0, 1fr))','fit-content(0)','0 1fr','repeat(auto-fill,minmax(0,1fr))'],
'font-variation-settings':['"wght" 400','"wght" 400, "wdth" 0'],
'width':['min(0px, 1px)'],'inset':['0','0 0'],'margin':['0','0 auto'],'gap':['0','0 0'],'border-radius':['0','0 / 0'],'flex':['1 1 0','0 0 0','1 0 auto','1'],
'background-position':['0 0','left 0 top 0'],'object-position':['0 0'],'stroke-width':['0','2'],'stroke-dasharray':['0 1','1,2'],'stroke-dashoffset':['0'],'letter-spacing':['0'],'text-indent':['0'],'line-height':['0'],'columns':['0'],'outline':['0'],'text-decoration-thickness':['0']
  };
  // With what is computed from them: lengths can be within numbers, as in 1px / 1em
  const both = {
'box-shadow':['1px 1px red','inset 0 0 5px 2px #123','0 0 red inset','1px 2px','none','red 1px 2px, 0 0 3px blue','1px 1px rgba(0,0,0,.5)','0 0 0 1em currentcolor','calc(0px) 0 red','inherit','0 0 0 RED','0 0 -1px red','inset red 0 0'],
'text-shadow':['1px 1px red','0 0 5px #123','red 0 0, 1px 1px','none','0 0 0 blue'],
'filter':['drop-shadow(1px 1px red)','drop-shadow(red 0 0 5px)','drop-shadow(0 0 0 blue) blur(0)','blur(0)','drop-shadow(0 0)'],
'opacity':['calc(1px / 1px)','sign(1px)','calc(1em / 2em)','calc(10px / 1em)','sign(1em - 20px)','tan(atan2(10px, 1in))'],
'z-index':['calc(100vw / 1vw)','sign(1rem)','round(calc(10px / 3px), 1)'],
'rotate':['atan2(1px, 1px)','atan2(1em, 16px)','calc(1deg * (1in / 1px))'],
'flex-grow':['calc(1in / 1px)','calc(1em / 1px)'], 'line-height':['calc(20px / 1em)','calc(1px / 1px + 1)'], 'scale':['calc(1in / 2in)','calc(32px / 1em) 1'], 'transition-duration':['calc(1s * (1px / 2px))'], 'aspect-ratio':['calc(1in / 1px) / 1'], 'font-size':['calc(1em * (2px / 1px))','calc(1px * (1em / 1px))'], 'width':['calc(1px * (1em / 1px))','calc(10px / 1em * 2em)','calc(1em * sign(1em - 1px))']
  };
  const set = (p, v) => { e.style.cssText = 'font-size:20px'; e.style.setProperty(p, v); return p + ': ' + v + ' -> ' + e.style.getPropertyValue(p); };
  for (const p in declared) for (const v of declared[p]) out.push(set(p, v));
  for (const p in both) for (const v of both[p]) out.push(set(p, v) + ' -> ' + getComputedStyle(e).getPropertyValue(p));
  e.remove();
}
out.push('end');
