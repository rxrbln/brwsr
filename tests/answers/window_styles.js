// Style objects, sheets and rules belong to the window of their document
var out = [], css = '@font-face { font-family: f; src: local(x) } @media (min-width: 1px) { b { color: red } } p { color: red } @keyframes k { from { top: 0 } } @property --z { syntax: "*"; inherits: false } @layer a { i { left: 0 } } @supports (top: 0) { u { left: 0 } }';
document.head.appendChild(document.createElement('style')).textContent = css;
var f = document.body.appendChild(document.createElement('iframe')), W = f.contentWindow, D = W.document;
D.head.appendChild(D.createElement('style')).textContent = css;
const say = (n, v) => out.push(n + ' ' + v), is = (n, o, name) => say(n, [window, W].map((w) => o instanceof w[name] ? 1 : 0).join('') + ' ' + Object.prototype.toString.call(o) + ' ' + (o.constructor === window[name] ? 'page' : o.constructor === W[name] ? 'frame' : 'other'));
for (const n of ['CSSStyleDeclaration', 'StyleSheet', 'CSSStyleSheet', 'StyleSheetList', 'CSSRuleList', 'MediaList', 'CSSRule', 'CSSStyleRule', 'CSSMediaRule', 'CSSFontFaceRule', 'CSSKeyframesRule', 'CSSKeyframeRule', 'CSSPropertyRule', 'CSSLayerBlockRule', 'CSSSupportsRule', 'CSSGroupingRule', 'CSSConditionRule'])
  say(n, [typeof W[n], W[n] !== window[n], W[n].prototype !== window[n].prototype, Object.getPrototypeOf(W[n].prototype) === W.Object.prototype, Object.getPrototypeOf(W[n]) === W.Function.prototype].join());
for (const [name, d, w] of [['page', document, window], ['frame', D, W]]) {
  const e = d.body.appendChild(d.createElement('p')), s = d.styleSheets[0], r = s.cssRules;
  is(name + ' style', e.style, 'CSSStyleDeclaration'); is(name + ' computed', w.getComputedStyle(e), 'CSSStyleDeclaration');
  is(name + ' sheets', d.styleSheets, 'StyleSheetList'); is(name + ' sheet', s, 'CSSStyleSheet'); is(name + ' rules', r, 'CSSRuleList'); is(name + ' media', s.media, 'MediaList');
  for (const x of r) { is(name + ' ' + x.constructor.name, x, x.constructor.name); if (x.cssRules && x.cssRules.length) { is(name + ' inner rules', x.cssRules, 'CSSRuleList'); is(name + ' inner', x.cssRules[0], x.cssRules[0].constructor.name); } }
  is(name + ' rule style', r[2].style, 'CSSStyleDeclaration'); is(name + ' descriptors', r[0].style, 'CSSStyleDeclaration'); is(name + ' keyframe style', r[3].cssRules[0].style, 'CSSStyleDeclaration');
  say(name + ' parents', [r[2].style.parentRule === r[2], r[2].parentStyleSheet === s, r[1].cssRules[0].parentRule === r[1], s.ownerNode.ownerDocument === d]);
}
is('computed by the other', getComputedStyle(D.querySelector('p')), 'CSSStyleDeclaration'); is('computed by the frame', W.getComputedStyle(document.querySelector('p')), 'CSSStyleDeclaration');
const made = new W.CSSStyleSheet(); made.replaceSync('q { top: 0 }'); is('made', made, 'CSSStyleSheet'); is('made rules', made.cssRules, 'CSSRuleList'); is('made rule', made.cssRules[0], 'CSSStyleRule'); is('made style', made.cssRules[0].style, 'CSSStyleDeclaration');
const e = D.createElement('div'), early = e.style; document.body.append(e); is('moved, kept', e.style, 'CSSStyleDeclaration'); say('moved same', early === e.style); const late = D.createElement('div'); document.body.append(late); is('moved, new', late.style, 'CSSStyleDeclaration');
const d = D.createElement('div'); d.innerHTML = '<form><select><option></select></form>'; document.body.append(d); const of = (o) => o instanceof W.Object ? 'frame' : o instanceof Object ? 'page' : 'other';
say('of a moved one', [d.style, d.dataset, d.classList, d.childNodes, d.children, d.attributes, d.querySelectorAll('*'), d.getElementsByTagName('b'), d.getBoundingClientRect(), d.getAttributeNames()].map(of).join());
const t = (n, g) => { try { g(); say(n, 'no error'); } catch (x) { say(n, x.name + ' ' + (x instanceof W.Error ? 'frame' : x instanceof Error ? 'page' : 'other') + ' ' + (x instanceof W.DOMException ? 'frame' : x instanceof DOMException ? 'page' : 'no')); } };
const s = D.querySelector('p').style, P = W.CSSStyleDeclaration.prototype;
t('no argument', () => s.getPropertyValue()); t('illegal', () => P.getPropertyValue.call({}, 'x')); t('page on frame', () => say('value', CSSStyleDeclaration.prototype.getPropertyValue.call(s, 'top') === ''));
t('computed is read-only', () => { W.getComputedStyle(D.body).color = 'red'; }); t('new', () => new W.CSSStyleDeclaration()); t('insertRule', () => D.styleSheets[0].insertRule('@@')); t('of a rule', () => D.styleSheets[0].deleteRule(99));
say('functions', [P.item !== CSSStyleDeclaration.prototype.item, P.item instanceof W.Function, s.item === P.item, P[Symbol.iterator] === W.Array.prototype.values, CSSStyleDeclaration.prototype[Symbol.iterator] === Array.prototype.values].join());
P.mine = 1; say('own member', [s.mine, document.body.style.mine, D.styleSheets[0].cssRules[2].style.mine, W.getComputedStyle(D.body).mine].join());
W.CSSRule.prototype.mark = 2; say('marked rule', [D.styleSheets[0].cssRules[2].mark, document.styleSheets[0].cssRules[2].mark].join());
s.color = 'red'; s.setProperty('top', '1px'); say('works', s.cssText + ' ' + s.length + ' ' + s[1] + ' ' + [...s].join()); D.styleSheets[0].cssRules[2].style.color = 'blue'; say('rule works', D.styleSheets[0].cssRules[2].cssText + ' ' + W.getComputedStyle(D.querySelector('p')).top);
out.push('end');
