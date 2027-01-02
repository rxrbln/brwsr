// CSS Grid 2, 7.2.5: lists of tracks move in transitions and animations when they have the same form
var out = [];
const d = document.body.appendChild(document.createElement('div')), s = getComputedStyle(d);
for (let i = 0; i < 3; ++i) d.appendChild(document.createElement('p')).style.cssText = 'margin:0;height:5px;min-width:0';
const way = (from, to, p = 'grid-template-columns', more = '') => {
  d.style.cssText = `display:grid;width:400px;height:200px;font-size:10px;transition:none;${more}${p}:${from}`; s[p]; s.getPropertyValue(p);
  d.style.transition = p + ' 10s linear'; d.style.setProperty(p, to); s.getPropertyValue(p);
  const l = [d.getAnimations().length];
  for (const t of [0, 2500, 5000]) { for (const a of d.getAnimations()) { a.pause(); a.currentTime = t; } l.push(s.getPropertyValue(p)); }
  out.push(from + ' > ' + to + ': ' + l.join(' | '));
};
way('100px', '200px'); way('100px 50px', '200px 100px'); way('100px', '200px 100px'); way('0fr', '1fr'); way('1fr 3fr', '3fr 1fr'); way('1fr', '100px'); way('100px 1fr', '200px 2fr');
way('50%', '100px'); way('10%', '50%'); way('1em', '3em'); way('auto', '100px'); way('100px auto', '200px auto'); way('minmax(10px,1fr)', 'minmax(30px,3fr)'); way('minmax(0,100px)', 'minmax(0,200px)');
way('fit-content(100px)', 'fit-content(200px)'); way('repeat(2,50px)', 'repeat(2,100px)'); way('repeat(2,50px)', '100px 100px'); way('repeat(2,50px)', 'repeat(3,100px)'); way('repeat(auto-fill,50px)', 'repeat(auto-fill,100px)');
way('[a] 100px [b]', '[a] 200px [b]'); way('[a] 100px [b]', '[c] 200px [d]'); way('none', '100px'); way('100px', 'none'); way('calc(10px + 10%)', '100px'); way('min-content', 'max-content'); way('subgrid', '100px');
way('0fr', '1fr', 'grid-template-rows'); way('10px 20px', '30px 40px', 'grid-template-rows'); way('100px', '200px', 'grid-auto-columns'); way('10px', '20px', 'grid-auto-rows');
way('100px', '200px', 'grid-template-columns', 'direction:rtl;');
// Several at once, by keyframes, and under `all`
const sheet = document.head.appendChild(document.createElement('style'));
sheet.textContent = '@keyframes k{from{grid-template-columns:10px 1fr}50%{grid-template-columns:30px 1fr}to{grid-template-columns:none}}@keyframes t{to{grid-template:30px/40px}}';
for (const [n, times] of [['k', [2500, 6000, 9000]], ['t', [5000]]]) { // each in an element of its own
  const e = document.body.appendChild(document.createElement('div')), c = getComputedStyle(e); e.style.cssText = `display:grid;width:400px;height:200px;grid-template:10px/20px;animation:${n} 10s linear`; c.width;
  const a = e.getAnimations()[0]; a.pause();
  for (const t of times) { a.currentTime = t; out.push('@keyframes ' + n + ' ' + t + ': ' + c.gridTemplateColumns + ' / ' + c.gridTemplateRows); }
  if (n == 'k') out.push(JSON.stringify(a.effect.getKeyframes().map(k => k.gridTemplateColumns)));
  e.remove();
}
d.style.cssText = 'display:grid;width:400px;height:200px;grid-template:10px/20px'; s.width; d.style.transition = 'all 10s linear'; d.style.gridTemplate = '30px/40px'; s.width; out.push('all: ' + d.getAnimations().map(a => a.transitionProperty).sort());
d.style.cssText = 'display:grid;width:400px;grid-template-columns:0px 400px'; s.width; d.style.transition = 'grid-template-columns 10s linear'; d.style.gridTemplateColumns = '200px 200px'; s.width;
for (const a of d.getAnimations()) { a.pause(); a.currentTime = 5000; } out.push('places: ' + [...d.children].map(c => c.offsetLeft - d.offsetLeft + ' ' + c.offsetWidth).join(', '));
d.style.cssText = 'display:grid;width:400px;grid-template-columns:50px 50px;gap:10px'; s.gridTemplateColumns; const a = d.animate({gridTemplateColumns: ['50px 50px', '150px 250px']}, 1000); a.pause(); a.currentTime = 500; out.push('by script: ' + s.gridTemplateColumns);
a.cancel(); out.push('canceled: ' + s.gridTemplateColumns);
d.style.cssText = 'display:grid;width:400px;height:100px'; d.textContent = ''; out.push('empty: ' + s.gridTemplateColumns + ' / ' + s.gridTemplateRows);
d.style.gridTemplateRows = '10px'; out.push('one row: ' + s.gridTemplateColumns + ' / ' + s.gridTemplateRows);
d.innerHTML = '<p style="position:absolute">x</p>'; out.push('out of flow: ' + s.gridTemplateColumns + ' / ' + s.gridTemplateRows);
d.remove(); sheet.remove();
out.push('end');
