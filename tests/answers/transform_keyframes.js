// CSS Transforms 2, 15: getKeyframes() of the styles names the functions as they are written
var out = [];
const sheet = document.head.appendChild(document.createElement('style'));
const make = c => { const e = document.body.appendChild(document.createElement('div')); e.className = c; return e; };
const say = (n, ...v) => out.push(n + ': ' + v.join(' | '));
for (const v of ['translate(1px)', 'translate(1px,2px)', 'translateX(1em)', 'translateY(50%)', 'translateZ(3px)', 'translate3d(1px,2px,3px)', 'scale(2)', 'scale(2,3)', 'scaleX(2)', 'scaleY(50%)', 'scaleZ(2)', 'scale3d(1,2,3)',
  'rotate(1turn)', 'rotateX(10deg)', 'rotateY(.5rad)', 'rotateZ(100grad)', 'rotate3d(1,1,0,45deg)', 'skew(10deg)', 'skew(10deg,20deg)', 'skewX(10deg)', 'skewY(10deg)', 'matrix(1,0,0,1,5,6)', 'perspective(10px)', 'perspective(none)',
  'translateX(1px) rotate(5deg) scaleX(2)', 'translate(calc(1px + 2%),0)', 'translate(1px,0)', 'scale(2,2)', 'scale(1,2)', 'translate3d(0,0,0)', 'scale3d(1,1,1)', 'rotate3d(0,0,1,10deg)', 'rotate3d(0,0,2,10deg)', 'rotate3d(0,0,-1,10deg)', 'rotate3d(0,0,0,10deg)', 'rotate3d(2,0,0,10deg)', 'rotate3d(-1,0,0,10deg)', 'matrix3d(1,0,0,0,0,1,0,0,0,0,1,0,0,0,5,1)', 'none']) {
  sheet.textContent = `@keyframes m{from{transform:${v}}to{transform:none}} .m{font-size:10px;animation:m 10s} .n{font-size:10px;transition:transform 10s} .n.on{transform:${v}}`;
  const e = make('m'), n = make('n'); getComputedStyle(n).transform; n.className = 'n on'; getComputedStyle(n).transform;
  say(v, e.getAnimations()[0].effect.getKeyframes()[0].transform, n.getAnimations().map(a => a.effect.getKeyframes()[1].transform)); e.remove(); n.remove();
}
for (const [p, v] of [['translate', '1px'], ['translate', '1px 2px 3px'], ['rotate', 'x 10deg'], ['rotate', '10deg'], ['rotate', '1 1 0 5deg'], ['rotate', '0 0 2 5deg'], ['rotate', '0 0 -1 5deg'], ['rotate', '2 0 0 5deg'], ['rotate', '0 -1 0 5deg'], ['rotate', 'z 5deg'], ['rotate', '0 0 0 5deg'], ['scale', '2'], ['scale', '2 3'], ['scale', '1 1 3']]) {
  sheet.textContent = `@keyframes m{from{${p}:${v}}to{${p}:none}} .m{animation:m 10s}`; const e = make('m'); say(p + ' ' + v, e.getAnimations()[0].effect.getKeyframes().map(k => k[p])); e.remove();
}
sheet.remove();
out.push('end');
