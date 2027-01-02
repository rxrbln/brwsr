// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
// HTML 3.1.5: forms, pictures, frames and plugins as properties of their document
var out = [];
(() => {
  const kind = (v) => Object.prototype.toString.call(v).slice(8, -1) + (v && v.nodeType === 1 && v.id ? '#' + v.id : ''), say = (n, ...v) => out.push(n + ' ' + v.join(' '));
  const all = ['f', 'i', 'im', 'em', 'ob', 'obid', 'fr', 'frid', 'two', 'x', 'idim', 'idonly', 'd', 'a', 'title', 'getElementById', '', 'deep', 'shade', 'inner'];
  const show = (n, d = document) => say(n, ...all.map((k) => k + ':' + kind(d[k]) + ':' + (k in d) + ':' + Object.hasOwn(d, k)));
  const byId = Document.prototype.getElementById, body = document.body;
  show('before');
  body.innerHTML = '<form name=f id=F></form><input name=i id=i><img name=im id=IM><embed name=em id=EM><object name=ob id=obid></object><iframe name=fr id=frid></iframe>' +
    '<form name=two id=T1></form><img name=two id=T2><img name=x id=idim><img id=idonly><div name=d id=d></div><a name=a id=a></a><form name=title></form><form name=getElementById></form><form name=""></form>' +
    '<object><embed name=deep></object><div id=host></div>';
  byId.call(document, 'host').attachShadow({ mode: 'open' }).innerHTML = '<form name=shade></form>';
  show('after');
  say('window', document.fr === byId.call(document, 'frid').contentWindow);
  say('several', document.two.length, [...document.two].map((e) => e.id));
  const f = document.f;
  say('same', f === byId.call(document, 'F'), f === document.f);
  document.f = 5;
  say('set', kind(document.f));
  f.name = 'g';
  say('renamed', kind(document.f), kind(document.g));
  f.setAttribute('name', 'h'); f.removeAttribute('name');
  say('removed', kind(document.g), kind(document.h));
  f.name = 'f'; f.remove();
  say('taken out', kind(document.f));
  body.prepend(f);
  say('back', kind(document.f));
  const t = byId.call(document, 'T1'); body.append(t);
  say('order', [...document.two].map((e) => e.id)); t.remove();
  say('one left', kind(document.two)); byId.call(document, 'T2').id = 'T3'; say('new id', kind(document.T3), kind(document.T2));
  const im = byId.call(document, 'idim'); im.name = ''; say('no name', kind(document.idim));
  const loose = document.createElement('form'); loose.name = 'loose'; say('loose', kind(document.loose));
  const sub = byId.call(document, 'frid').contentDocument; sub.body.innerHTML = '<form name=f id=S></form><form name=body></form>';
  say('frame', kind(sub.f), kind(sub.body), kind(document.f), 'submit' in sub.f); sub.adoptNode(f); say('adopted', kind(document.f)); sub.body.prepend(f);
  say('moved', kind(document.f), sub.f.length, [...sub.f].map((e) => e.id));
  body.innerHTML = ''; show('empty');
  let n = 0; for (let k = 0; k < 2000; k++) { const e = document.createElement('form'); e.name = 'n' + k; body.append(e); if (document['n' + k] === e) n++; }
  say('many', n); body.textContent = ''; say('none', kind(document.n0), kind(document.n1999));
  out.push('end');
})();
