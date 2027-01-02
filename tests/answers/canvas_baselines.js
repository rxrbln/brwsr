// The distances that CSS and the canvas standard give, whatever the font is
var out = [];
const c = document.createElement('canvas').getContext('2d'), near = (a, b) => Math.abs(a - b) < 0.02 ? 'ok' : a + ' instead of ' + b;
for (const f of ['sans-serif', 'serif', 'monospace']) {
  c.font = '100px ' + f; c.textBaseline = 'alphabetic';
  const m = c.measureText('Hg'), at = (b) => { c.textBaseline = b; return -c.measureText('Hg').alphabeticBaseline; };
  out.push(f + ' em ' + near(m.emHeightAscent + m.emHeightDescent, 100));
  for (const [b, y] of [['alphabetic', 0], ['top', m.emHeightAscent], ['middle', (m.emHeightAscent - m.emHeightDescent) / 2], ['bottom', -m.emHeightDescent], ['hanging', m.hangingBaseline], ['ideographic', m.ideographicBaseline]]) out.push(f + ' ' + b + ' ' + near(at(b), y));
  c.textBaseline = 'middle';
  const n = c.measureText('Hg');
  out.push(f + ' sum ' + [near(n.fontBoundingBoxAscent + n.fontBoundingBoxDescent, m.fontBoundingBoxAscent + m.fontBoundingBoxDescent), near(n.emHeightAscent, 50), near(n.emHeightDescent, 50)]);
}
out.push('end');
