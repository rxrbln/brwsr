// Where align-content puts the content of blocks, cells, rows, grids and columns: top of each child relative to the box
var out = [];
const root = document.body.appendChild(document.createElement('div'));
const values = ['normal', 'baseline', 'first baseline', 'stretch', 'start', 'end', 'center', 'flex-start', 'flex-end', 'safe end', 'unsafe end', 'safe center',
  'space-between', 'space-around', 'space-evenly'];
const show = (box) => [...box.querySelectorAll('i')].map((e) => Math.round((e.getBoundingClientRect().top - box.getBoundingClientRect().top) * 100) / 100).join();
const put = (style, html) => { root.innerHTML = `<div style="${style}">${html}</div>`; return root.firstChild; };
const bar = '<i style="display:block;height:20px;width:30px"></i>', two = bar + bar;
// Computed values, which also show what is no value
for (const p of ['align-content', 'justify-content', 'place-content', 'align-self', 'justify-items'])
  out.push(p + ' ' + [...values, 'last', 'first', 'baseline baseline', 'baseline center', 'safe baseline', 'left'].map((v) => { const e = put('', ''); e.style.setProperty(p, v); return e.style.getPropertyValue(p) + '/' + getComputedStyle(e).getPropertyValue(p); }).join(' | '));
const kinds = {
  'block': 'height:100px', 'block low': 'height:30px', 'block min': 'min-height:100px', 'block auto': '', 'block border box': 'height:100px;box-sizing:border-box;padding:10px 0 20px;border:1px solid',
  'inline-block': 'display:inline-block;height:100px', 'flow-root': 'display:flow-root;height:100px', 'list': 'display:list-item;height:100px', 'absolute': 'position:absolute;top:0;bottom:0;height:100px',
  'scrolls': 'overflow:auto;height:30px', 'columns': 'columns:2;height:100px',
  'row wrap': 'display:flex;flex-wrap:wrap;width:30px;height:100px', 'row wrap low': 'display:flex;flex-wrap:wrap;width:30px;height:30px', 'row wrap back': 'display:flex;flex-wrap:wrap-reverse;width:30px;height:100px', 'row': 'display:flex;height:100px',
  'grid': 'display:grid;grid-auto-rows:20px;height:100px', 'grid low': 'display:grid;grid-auto-rows:20px;height:30px',
};
for (const [name, style] of Object.entries(kinds)) for (const v of values) out.push(name + ' ' + v + ': ' + show(put(style + ';align-content:' + v, two)));
for (const va of ['baseline', 'top', 'middle', 'bottom']) for (const v of values) {
  root.innerHTML = `<table style="border-spacing:0"><tr><td style="padding:0;height:100px;vertical-align:${va};align-content:${v}">${bar}</td><td style="padding:0;font-size:40px">x</td></tr></table>`;
  out.push('cell ' + va + ' ' + v + ': ' + show(root.querySelector('td')));
}
// What is around a box whose content is aligned
for (const v of ['normal', 'start', 'center', 'end', 'baseline']) {
  const e = put('height:100px;align-content:' + v, `<div style="float:left;width:10px;height:50px"></div><div style="margin:15px 0"><i style="display:block;height:20px"></i></div>`);
  out.push('floats and margins ' + v + ': ' + show(e) + ' ' + Math.round(e.getBoundingClientRect().top - root.getBoundingClientRect().top));
  const a = put('position:relative;height:100px;align-content:' + v, `<i style="position:absolute;height:5px;width:5px"></i><i style="position:absolute;top:3px;height:5px;width:5px"></i>${bar}<i style="position:absolute;height:5px;width:5px"></i>`);
  out.push('absolute children ' + v + ': ' + show(a));
  const s = put('overflow:auto;height:30px;align-content:' + v, two);
  out.push('scrolled ' + v + ': ' + [s.scrollTop, s.scrollHeight, (s.scrollTop = 1000, s.scrollTop), (s.scrollTop = -1000, s.scrollTop)]);
  const m = put('align-content:' + v, '<div style="margin:12px 0;height:5px"></div>');
  out.push('margins through ' + v + ': ' + m.offsetHeight + ' ' + Math.round(m.getBoundingClientRect().top - root.getBoundingClientRect().top));
}
// Controls, fieldsets, text on the baseline of a row, and other directions
for (const v of ['normal', 'start', 'center', 'end', 'baseline', 'unsafe end']) {
  const inside = (html) => { root.innerHTML = html; const b = root.querySelector('[id=b]'), i = root.querySelector('i'); return Math.round(i.getBoundingClientRect().top - b.getBoundingClientRect().top); };
  out.push('other boxes ' + v + ': ' + [
    inside(`<button id=b style="height:100px;padding:0;border:0;align-content:${v}">${bar}</button>`),
    inside(`<fieldset id=b style="height:100px;padding:0;border:0;align-content:${v}"><legend style="height:10px;padding:0"></legend>${bar}</fieldset>`),
    inside(`<table style="border-spacing:0;line-height:50px;font-size:40px"><tr><td style="padding:30px 0 0;vertical-align:baseline">x</td><td id=b style="padding:0;height:200px;align-content:${v};vertical-align:top">x<i style="display:inline-block"></i></td></tr></table>`),
    inside(`<div style="display:flex;height:100px"><div id=b style="align-content:${v}">${bar}</div></div>`),
    inside(`<div style="display:grid;height:100px"><div id=b style="align-content:${v}">${bar}</div></div>`),
    inside(`<div style="height:200px"><div id=b style="height:50%;align-content:${v}">${bar}</div></div>`),
  ]);
  root.innerHTML = `<div id=b style="writing-mode:vertical-lr;width:100px;height:50px;align-content:${v}">${bar}</div><div style="writing-mode:vertical-rl;width:100px;height:50px;align-content:${v}">${bar}</div>`;
  out.push('vertical ' + v + ': ' + [...root.children].map((b) => Math.round(b.firstChild.getBoundingClientRect().left - b.getBoundingClientRect().left)));
}
// The content goes back and forth when the value or the height changes
{ const e = put('height:100px', two), l = [];
  for (const [p, v] of [['align-content', 'center'], ['height', '60px'], ['align-content', 'end'], ['height', 'auto'], ['height', '80px'], ['align-content', ''], ['align-content', 'end']]) { e.style.setProperty(p, v); l.push(show(e)); }
  e.firstChild.style.height = '40px'; l.push(show(e)); e.lastChild.remove(); l.push(show(e)); out.push('changes ' + l.join(' | ')); }
// Absolute boxes with their static position in the content, blocks and words, and in cells
for (const v of ['center', 'end', 'unsafe end']) {
  const a = '<b style="position:absolute;height:5px;width:5px"></b>', l = [];
  const tops = (html) => { root.innerHTML = html; const top = root.firstChild.getBoundingClientRect().top; l.push([...root.querySelectorAll('b')].map((e) => Math.round(e.getBoundingClientRect().top - top)).join()); };
  for (const pos of ['static', 'relative']) {
    tops(`<div style="position:${pos};font:10px/20px sans-serif;height:100px;align-content:${v}">${a}word${a}<div><div>${a}</div></div></div>`);
    tops(`<div style="position:${pos};height:10px;align-content:${v}">${bar}${a.replace('<b', '<b class=d').replace('5px"', '5px;display:block"')}</div>`);
    for (const how of ['align-content:' + v, 'vertical-align:' + (v == 'center' ? 'middle' : 'bottom')])
      tops(`<table style="border-spacing:0"><tr><td style="padding:0;position:${pos};height:100px;${how}">${a}${bar}<div>${a}</div><b style="position:absolute;top:0;height:5px;width:5px"></b></td></tr></table>`);
  }
  out.push('static places ' + v + ': ' + l.join(' | '));
}
// By CSS Align 5.1; Chromium does not know this value yet
if (CSS.supports('align-content', 'last baseline')) for (const [kind, style] of Object.entries(kinds)) out.push(kind + ' last baseline: ' + show(put(style + ';align-content:last baseline', two)));
root.remove();
out.push('end');
