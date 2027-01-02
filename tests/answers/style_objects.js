// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
// CSSOM 6.6: what the style of an element, of a rule and the computed one show to scripts
var out = [];
(() => {
  const J = JSON.stringify, P = CSSStyleDeclaration.prototype, names = (s) => Object.keys(s).filter((k) => !/^\d/.test(k));
  const t = (n, f) => { let r; try { r = f(); } catch (e) { r = '! ' + e.name; } out.push(n + ' ' + (Array.isArray(r) ? r.map(String).join() : r)); };
  document.body.innerHTML = '<style id=s>#d { color: red; --own: 1 } p::before { content: "x"; color: lime }</style><div id=d style="color:red;margin-top:1px"></div><p id=p></p>';
  const d = document.getElementById('d'), c = getComputedStyle(d), rule = document.getElementById('s').sheet.cssRules[0], rs = rule.style, all = [d.style, c, rs];
  const fresh = (css = 'color: red') => { const e = document.createElement('i'); e.style.cssText = css; return e; };
  const own = (s, k) => { const x = Object.getOwnPropertyDescriptor(s, k); return x ? [x.value, +x.writable, +x.enumerable, +x.configurable].join('/') : 'none'; };
  t('keys', () => [Object.keys(d.style).slice(0, 3), names(d.style).slice(-2), names(d.style).join() === names(d.style).sort().join(), names(c).join() === names(rs).join(), names(c).join() === names(d.style).join()]);
  t('has keys', () => ['color', 'backgroundColor', 'webkitTransform', 'webkitTextFillColor', 'float', 'wordWrap', 'all', 'font', 'background-color', 'cssFloat', 'cssText', 'MozTransform'].map((k) => +names(d.style).includes(k)).join(''));
  t('indices', () => all.map((s) => s.length === Object.keys(s).length - names(s).length && s.length > 1));
  t('for in', () => { const f = []; for (const k in c) f.push(k); return f.slice(-10); });
  t('copies', () => [Object.assign({}, d.style).color, JSON.parse(J(d.style))[0], { ...c }.display, Object.entries(c).filter(([k]) => k === 'display')]);
  t('prototype', () => [all.every((s) => Object.getPrototypeOf(s) === P), String(c), P[Symbol.iterator] === Array.prototype.values, Object.getOwnPropertyDescriptor(P, 'cssText').get.name, P.setProperty.length, P.item.length]);
  t('spread', () => [[...d.style].join(), [...rs].join(), [...c].length === c.length]);
  t('names', () => ['color', 'background-color', 'cssFloat', 'float', 'WebkitTransform', '-webkit-transform', 'webkit-transform', 'MozTransform', '--own', '1', '99', 'Color', 'background-Color', 'all', 'cssText', 'toString', 'zIndex ', 'wordWrap', 'gridGap', 'inset', 'foo']
    .map((n) => n + ':' + +(n in d.style) + +Object.hasOwn(d.style, n) + ':' + typeof d.style[n]).join(' '));
  t('descriptors', () => all.map((s) => ['color', '0', 'zoom', 'zzz', 'cssFloat', '9999'].map((n) => own(s, n)).join(' ')).join(' | '));
  t('added', () => { const s = fresh().style; s.foo = 1; return [s.foo, 'foo' in s, own(s, 'foo'), Object.keys(s).includes('foo'), s.cssText, delete s.foo, s.foo]; });
  t('added to computed', () => { c.foo = 1; return [c.foo, delete c.foo, c.foo]; });
  t('computed color', () => { c.color = 'blue'; }); t('computed cssText', () => { c.cssText = 'color:blue'; }); t('computed setProperty', () => c.setProperty('color', 'blue')); t('computed removeProperty', () => c.removeProperty('color'));
  t('computed index', () => { 'use strict'; c[0] = 'x'; }); t('computed text', () => [J(c.cssText), J(c.getPropertyPriority('color')), c.parentRule]);
  t('index', () => { 'use strict'; d.style[0] = 'x'; }); t('index behind', () => { 'use strict'; d.style[99] = 'x'; }); t('loose index', () => { d.style[0] = 'x'; return d.style[0]; }); t('length', () => { 'use strict'; d.style.length = 3; }); t('parentRule', () => { 'use strict'; d.style.parentRule = 3; });
  t('delete', () => { const s = fresh().style; return [delete s.color, s.color, delete s[0], s[0], delete s.zoom, Reflect.deleteProperty(s, '99')]; }); t('delete index', () => { 'use strict'; delete d.style[0]; });
  t('define', () => { const s = fresh().style; return [Reflect.defineProperty(s, 'color', { value: 'lime' }), s.cssText, Reflect.defineProperty(s, 'color', { get() { } }), s.color, Reflect.defineProperty(s, 'bar', { value: 5, configurable: true }), s.bar]; });
  t('no element', () => { const x = getComputedStyle(fresh()); return [x.length, names(x).length > 300, J(x.color), x[0], '0' in x, own(x, 'color')]; });
  t('pseudo', () => { const x = getComputedStyle(document.getElementById('p'), '::before'); return [x.color, x.content, x.length === c.length]; });
  t('borrowed', () => [P.getPropertyValue.call(c, 'color'), P.getPropertyValue.call(rs, 'COLOR'), P.item.call(d.style, 0)]);
  t('illegal', () => P.getPropertyValue.call({}, 'color')); t('illegal length', () => P.length); t('illegal proxy', () => new Proxy(d.style, {}).cssText); t('constructor', () => new CSSStyleDeclaration());
  t('too few', () => [() => d.style.getPropertyValue(), () => d.style.setProperty('a'), () => d.style.item(), () => d.style.removeProperty(), () => d.style.getPropertyPriority()].map((f) => { try { return f(); } catch (e) { return e.message; } }).join(' | '));
  t('inherits', () => { const s = fresh().style, o = Object.create(s); o.color = 'blue'; o.x1 = 2; return [o.color, s.color, Object.keys(o), o.margin === '']; });
  t('item', () => [J(d.style.item(-1)), d.style.item(0), d.style.item('1'), J(d.style.item(1e9)), J(c.item(5000))]);
  t('priority', () => { const s = fresh().style; s.setProperty('width', '1px', 'IMPORTANT'); s.setProperty('top', '1px', 'no'); return [s.getPropertyPriority('width'), s.width, s.cssText, J(s.getPropertyPriority('color'))]; });
  t('cssFloat', () => { const s = fresh('').style; s.cssFloat = 'left'; const r = [s.cssFloat, s.float, s.cssText]; s.cssFloat = ''; return [...r, J(s.float)]; });
  t('rule', () => { rs.color = 'green'; rs.setProperty('top', '1px'); rs['background-color'] = 'red'; return [rs.cssText, rule.cssText, rs.length, rs.removeProperty('top'), rs.getPropertyValue('--own'), rs.parentRule === rule, rule.style === rs, getComputedStyle(d).backgroundColor]; });
  t('rule text', () => { rs.cssText = 'width: 7px'; rs.foo = 1; return [rule.cssText, getComputedStyle(d).width, rs.foo]; });
  t('values', () => { const s = fresh().style, o = []; for (const v of [null, 'red', undefined, 'red', 'nope', '', { toString: () => 'blue' }]) { s.color = v; o.push(J(s.color)); } return o; });
  t('symbol', () => { d.style.color = Symbol(); }); t('throws', () => { d.style.color = { toString() { throw new RangeError(); } }; });
  t('setProperty', () => { const s = fresh().style, o = []; for (const a of [['color', null], ['COLOR', 'blue'], ['color', 'nope'], ['color', 'lime', 'nope'], ['backgroundColor', 'red'], ['--X', 'a b']]) { s.setProperty(...a); o.push(J(s.cssText)); } return o; });
  t('value of', () => [J(c.getPropertyValue('backgroundColor')), c.getPropertyValue('BACKGROUND-color'), c.getPropertyValue('--own'), J(c.getPropertyValue('foo'))]);
  t('extensible', () => [Object.isExtensible(d.style), Reflect.preventExtensions(d.style)]);
  t('assign', () => Object.assign(fresh('').style, { color: 'red', width: '3px' }).cssText);
  t('identity', () => [d.style === d.style, getComputedStyle(d) === getComputedStyle(d), getComputedStyle.length]);
  t('kept', () => { const s = fresh().style; for (let i = 0; i < 3e4; i++) ({ a: [i] }); s.width = '2px'; return s.cssText; });
  out.push('end');
})();
