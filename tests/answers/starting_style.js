// @starting-style (CSS Transitions 2, 3.2): where the transitions of an element start that had no style or was not shown
const out = [];
const sheet = document.createElement('style');
document.head.append(sheet);
const frame = () => new Promise(r => requestAnimationFrame(() => r()));
const list = (d, o) => d.getAnimations(o).map(a => a.transitionProperty).sort().join();
const at = (d, ms, ...names) => {
  for (const a of d.getAnimations()) { a.pause(); a.currentTime = ms; }
  const c = getComputedStyle(d);
  return names.map(n => c[n]).join(' ');
};
const made = (css, tag = 'div') => {
  sheet.textContent = css;
  const d = document.createElement(tag);
  d.className = 'a';
  document.body.append(d);
  return d;
};
const say = (name, ...v) => out.push(name + ': ' + v.join(' | '));
const T = 'transition: opacity 100s linear, width 100s linear;';
(async () => {
  let d = made(`.a { opacity: 1; ${T} } @starting-style { .a { opacity: 0; } }`);
  say('new', getComputedStyle(d).opacity, list(d), at(d, 25000, 'opacity'));
  d.className = 'a b';
  say('once only', list(d), (d.remove(), list(d)));
  document.body.append(d);
  say('put in again', getComputedStyle(d).opacity, list(d));
  d.remove();

  d = made(`.a { opacity: 1; width: 100px; ${T} @starting-style { opacity: 0.5; width: 20px } }`);
  say('nested', list(d), at(d, 50000, 'opacity', 'width'));
  d.remove();

  d = made(`.a { ${T} @starting-style { opacity: 0 } } .a { opacity: 0.8 }`);
  say('order counts', list(d), getComputedStyle(d).opacity);
  d.remove();
  d = made(`.a { ${T} opacity: 0.8 !important; @starting-style { opacity: 0 } }`);
  say('important', list(d), getComputedStyle(d).opacity);
  d.remove();

  d = made(`.a { opacity: 1; } @starting-style { .a { opacity: 0; } }`);
  say('without a transition', list(d), getComputedStyle(d).opacity);
  d.remove();

  d = made(`.a { ${T} display: none; opacity: 1; @starting-style { opacity: 0 } } .a.on { display: block }`);
  say('not shown', list(d), getComputedStyle(d).opacity);
  d.classList.add('on');
  say('shown', getComputedStyle(d).display, list(d), at(d, 30000, 'opacity'));
  d.classList.remove('on');
  say('hidden', getComputedStyle(d).display, list(d));
  d.classList.add('on');
  say('shown again', list(d), at(d, 30000, 'opacity'));
  d.remove();

  d = made(`.a { transition: opacity 100s linear, display 100s allow-discrete; display: none; opacity: 0; }
    .a.on { display: block; opacity: 1; @starting-style { opacity: 0 } }`);
  getComputedStyle(d).opacity;
  d.classList.add('on');
  say('discrete in', getComputedStyle(d).display, list(d), at(d, 30000, 'opacity', 'display'));
  for (const a of d.getAnimations()) a.finish();
  await frame();
  d.classList.remove('on');
  say('discrete out', getComputedStyle(d).display, list(d), at(d, 30000, 'opacity', 'display'));
  d.remove();

  d = made(`.p { display: none } .p.on { display: block } .a { ${T} opacity: 1; @starting-style { opacity: 0 } }`, 'section');
  d.className = 'p';
  d.innerHTML = '<div class=a></div>';
  const inner = d.firstChild;
  getComputedStyle(d).opacity;
  d.classList.add('on');
  say('inside of what is shown', list(inner), at(inner, 40000, 'opacity'));
  d.remove();

  d = made(`.a { font-size: 10px; width: 10em; ${T} @starting-style { font-size: 20px; width: 1em } }`);
  say('its own font', list(d), at(d, 0, 'width'), at(d, 50000, 'width'));
  d.remove();
  d = made(`.a { --w: 100px; width: var(--w); ${T} @starting-style { --w: 50px } }`);
  say('variables', list(d), at(d, 50000, 'width'));
  d.remove();
  d = made(`.a { ${T} width: 50px } @media (min-width: 1px) { @starting-style { .a { opacity: 0 } } } @starting-style { @supports (width: 1px) { .a { width: 10px } } @media (max-width: 1px) { .a { width: 90px } } }`);
  say('with conditions', list(d), at(d, 0, 'opacity', 'width'));
  d.remove();
  d = made(`@layer x, y; @layer y { .a { ${T} opacity: 1; @starting-style { opacity: 0.4 } } } @layer x { @starting-style { .a { opacity: 0.2 } } }`);
  say('layers', list(d), at(d, 0, 'opacity'));
  d.remove();

  d = made(`.h { color: rgb(200, 0, 0); transition: color 100s linear; @starting-style { color: rgb(0, 0, 0) } } .i { transition: color 100s linear; @starting-style { color: inherit } } .b::before { content: 'x'; @starting-style { content: 'wrong' } }`);
  d.className = 'h b';
  say('color', list(d), at(d, 50000, 'color'), getComputedStyle(d, '::before').content);
  d.remove();

  const host = made('');
  host.attachShadow({mode: 'open'}).innerHTML = `<style>:host { ${T} opacity: 1 } ::slotted(b) { ${T} display: block; width: 11px } @starting-style { :host { opacity: 0.1 } ::slotted(b) { width: 1px } } i { ${T} display: block; width: 7px; @starting-style { width: 3px } }</style><slot></slot><i part=p></i>`;
  const b = host.appendChild(document.createElement('b')), i = host.shadowRoot.querySelector('i');
  say('host', list(host), at(host, 0, 'opacity'));
  say('slotted', list(b), at(b, 0, 'width'));
  say('in the shadow tree', list(i), at(i, 0, 'width'));
  host.remove();
  sheet.textContent = `@starting-style { ::part(p) { opacity: 0.3 } }`;
  document.body.append(host);
  say('part', list(i), at(i, 0, 'opacity', 'width'));
  host.remove();

  d = made(`.a { ${T} } @starting-style { .a { opacity: 0 } }`);
  getComputedStyle(d).opacity;
  const late = document.createElement('style');
  late.textContent = '@starting-style { .a { width: 1px } }';
  document.head.append(late);
  say('a sheet that comes later', list(d));
  late.remove();
  say('rule', sheet.sheet.cssRules[1].constructor.name, sheet.sheet.cssRules[1].cssText.replace(/\s+/g, ' '));
  d.remove();

  const f = document.body.appendChild(document.createElement('iframe')), inside = f.contentDocument;
  inside.body.innerHTML = `<style>p { ${T} @starting-style { opacity: 0 } }</style><p>first</p>`;
  say('in a frame', list(inside.querySelector('p')), at(inside.querySelector('p'), 25000, 'opacity'));
  const second = inside.body.appendChild(inside.createElement('p'));
  say('later in a frame', list(second), at(second, 25000, 'opacity'));
  f.remove();

  const dialog = made(`dialog { ${T} opacity: 0; } dialog[open] { opacity: 1; @starting-style { opacity: 0 } }`, 'dialog');
  getComputedStyle(dialog).opacity;
  dialog.showModal();
  say('dialog', list(dialog), at(dialog, 25000, 'opacity'));
  dialog.close();
  dialog.remove();
  const ev = [];
  d = made(`.a { transition: opacity 20ms; @starting-style { opacity: 0 } }`);
  for (const t of ['transitionrun', 'transitionstart', 'transitionend']) d.addEventListener(t, e => ev.push(e.type + ' ' + e.propertyName));
  await new Promise(r => { d.addEventListener('transitionend', r); setTimeout(r, 3000); });
  say('events', ev.join());
  out.push('end');
})();
