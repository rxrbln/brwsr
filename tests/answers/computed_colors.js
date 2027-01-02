// CSS Color 4, 15: computed colors keep their color space and what is outside of sRGB
var out = [];
const sheet = document.head.appendChild(document.createElement('style'));
const e = document.body.appendChild(document.createElement('div')), kid = e.appendChild(document.createElement('span')), c = getComputedStyle(e), k = getComputedStyle(kid);
// Two digits of what is converted: the matrices of browsers differ behind them
const say = (n, ...v) => out.push(n + ': ' + v.join(' | ').replace(/-?\d+\.\d{2,}/g, x => +(+x).toPrecision(2)));
for (const v of ['red', '#12345678', 'rgb(10 20 30 / .5)', 'rgb(10.6 20.4 none)', 'rgb(300 -20 30)', 'hsl(120 50% 50%)', 'hsl(none 50% 50%)', 'hwb(120 10% 20%)', 'transparent',
  'color(srgb .2 .4 .6)', 'color(srgb 1.2 -.4 .6)', 'color(srgb 20% 40% 60% / 50%)', 'color(srgb none .5 none / none)', 'color(srgb-linear .2 .4 .6)', 'color(display-p3 1 .5 0)', 'color(a98-rgb .1 .2 .3)', 'color(prophoto-rgb .1 .2 .3)', 'color(rec2020 .1 .2 .3)',
  'color(xyz .1 .2 .3)', 'color(xyz-d50 .1 .2 .3)', 'color(xyz-d65 .1 .2 .3)', 'color(srgb .123456789 .5 1)', 'color(srgb calc(1/4) .5 1)',
  'lab(50 40 20)', 'lab(50% 40% 20%)', 'lab(150 40 20)', 'lab(50 40 20 / .5)', 'lab(none 40 none)', 'lch(50 40 200)', 'lch(50 40 400)', 'lch(50 -40 20)', 'lch(50 40 none)', 'lch(50% 20% .5turn)',
  'oklab(.5 .1 .1)', 'oklab(50% 50% 20%)', 'oklab(1.5 .1 .1)', 'oklch(.6 .2 150)', 'oklch(60% 50% 150deg / 25%)', 'oklch(.6 .2 -30)',
  'color-mix(in srgb, red, blue)', 'color-mix(in srgb, red 20%, blue 30%)', 'color-mix(in lab, red, blue)', 'color-mix(in lch, red, blue)', 'color-mix(in oklab, red, blue)', 'color-mix(in oklch, red, blue)', 'color-mix(in hsl, red, blue)', 'color-mix(in hwb, red, blue)',
  'color-mix(in display-p3, red, blue)', 'color-mix(in xyz, red, blue)', 'color-mix(in srgb, currentcolor, blue)', 'color-mix(in oklab, transparent, oklab(.5 none .1))',
  'rgb(from red r g b)', 'rgb(from red r g 128)', 'hsl(from red h s l)', 'hwb(from red h w b)', 'lab(from red l a b)', 'oklch(from red l c h)', 'oklch(from red calc(l * .5) c h / .5)', 'color(from red srgb r g b)', 'color(from red display-p3 r g b)', 'rgb(from color(srgb 1.5 0 0) r g b)',
  'light-dark(oklab(.5 .1 .1), red)', 'light-dark(red, oklab(.5 .1 .1))']) {
  e.style.cssText = 'color:rgb(1,2,3)'; e.style.backgroundColor = v; say(v, e.style.backgroundColor, c.backgroundColor);
}
const wide = 'color(srgb 1.2 .4 -.1)', lab = 'oklab(0.5 0.1 0.05)';
for (const p of ['color', 'background-color', 'border-top-color', 'border-right-color', 'border-bottom-color', 'border-left-color', 'outline-color', 'text-decoration-color', 'column-rule-color', 'caret-color', 'accent-color', 'fill', 'stroke', 'stop-color', 'flood-color', 'lighting-color',
  '-webkit-text-fill-color', '-webkit-text-stroke-color']) { e.style.cssText = p + ':' + lab; say(p, c.getPropertyValue(p), k.getPropertyValue(p)); }
e.style.cssText = `color:${lab};border:1px solid;outline:1px solid;box-shadow:1px 1px;text-shadow:1px 1px;text-decoration:underline`;
say('currentcolor', c.color, c.borderTopColor, c.outlineColor, c.boxShadow, c.textShadow, c.textDecorationColor, c.columnRuleColor, c.fill, k.color, k.borderTopColor);
e.style.cssText = `box-shadow:1px 1px ${wide};text-shadow:1px 1px ${lab};filter:drop-shadow(1px 1px ${lab});background-image:linear-gradient(${wide},${lab});scrollbar-color:${lab} ${wide}`;
say('lists', c.boxShadow, c.textShadow, c.filter, c.backgroundImage, c.scrollbarColor);
e.style.cssText = `--a:${lab};color:var(--a);background:${wide};border:1px solid ${lab};outline:2px solid ${lab}`; say('shorthands', c.color, c.background, c.border, c.outline);
e.style.cssText = `color:${lab}`; e.style.color = 'red'; say('back to a name', c.color);
e.style.cssText = `color:red;background:color-mix(in srgb, currentcolor 50%, ${lab})`; say('mixed with currentcolor', c.backgroundColor);
// Steps between two of them, by transitions and animations
for (const [a, b] of [['red', 'blue'], ['red', lab], [lab, 'red'], [lab, 'oklab(0.7 0 0)'], [lab, 'oklch(0.7 0.2 80)'], ['oklch(0.7 0.2 20)', 'oklch(0.7 0.2 330)'], ['lab(50 40 20)', 'lch(50 40 20)'], [wide, 'color(srgb 0 0 0 / 0)'], ['color(display-p3 1 0 0)', 'color(display-p3 0 1 0)'], ['color(srgb-linear 1 0 0)', 'color(srgb-linear 0 1 0)'],
  ['transparent', lab], ['color(srgb 1 0 0)', 'blue'], ['hsl(120 50% 50%)', 'hsl(240 50% 50%)'], ['currentcolor', lab]]) {
  sheet.textContent = `@keyframes m{from{background-color:${a}}to{background-color:${b}}} .m{color:rgb(0,128,0);animation:m 10s linear -5s paused} .t{color:rgb(0,128,0);background-color:${a}} .t.on{background-color:${b};transition:background-color 10s linear -5s}`;
  e.style.cssText = ''; e.className = 'm'; const r = [c.backgroundColor, ...e.getAnimations()[0].effect.getKeyframes().map(f => f.backgroundColor)];
  e.className = ''; c.backgroundColor; e.className = 't'; c.backgroundColor; e.className = 't on'; r.push(c.backgroundColor); e.className = ''; c.backgroundColor; say(a + ' to ' + b, ...r);
}
sheet.textContent = '';
const w = e.animate({ color: [lab, wide] }, 10000); w.pause(); w.currentTime = 2500; say('animate()', c.color, k.color); w.cancel();
const s = e.animate({ boxShadow: ['1px 1px ' + lab, '3px 3px oklab(0.7 0 0)'] }, 10000); s.pause(); s.currentTime = 5000; say('shadows', c.boxShadow); s.cancel();
e.style.cssText = 'background-color:' + lab; const d = e.animate({ backgroundColor: ['oklab(0.1 0.1 0.1)', 'oklab(0.1 0.1 0.1)'] }, { duration: 10000, composite: 'add' }); d.pause(); say('added', c.backgroundColor); d.cancel();
e.remove(); sheet.remove();
out.push('end');
