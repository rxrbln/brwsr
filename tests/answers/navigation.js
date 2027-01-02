// Navigation API (HTML 7.2.6): order of its events and promises, entries, interception, and who starts a navigation
document.body.style.height = '5000px'; document.body.innerHTML = `<a id=l href="?link">l</a><a id=h href="#hash" >h</a><a id=dl href="?dl" download="x.txt">d</a><a id=ab href="?blank" target=_blank>b</a><form id=fg action="?get"><input name=a value=1><button id=bg name=b value=2>g</button></form><form id=fp method=post action="?post"><input name=a value=1><button id=bp>p</button></form><input id=i>`;
for (const e of document.querySelectorAll('[id]')) globalThis[e.id] = e;
var out = [], log = (...a) => { out.push(a.map((v) => v === undefined ? 'undefined' : typeof v === 'string' ? v : JSON.stringify(v)).join(' ')); };
const place = () => location.search + location.hash, ids = new Map(), wait = (ms) => new Promise((r) => setTimeout(r, ms));
const no = (s) => { if (s === '') return '""'; if (!ids.has(s)) ids.set(s, ids.size + 1); return ids.get(s); };
const E = (e) => e === null ? 'null' : e === undefined ? 'undefined' : [e.constructor.name, e.url.replace(/^.*\/[^?#]*/, ''), 'k' + no(e.key), 'i' + no(e.id), e.index, e.sameDocument, e.getState()].map((v) => v === undefined ? 'undefined' : v).join(',');
const all = () => navigation.entries().map(E).join(' | ') + ' @' + navigation.currentEntry.index + ' ' + [navigation.canGoBack, navigation.canGoForward];
const T = () => { const t = navigation.transition; return t ? 'T(' + t.navigationType + ' ' + E(t.from) + ')' : 'T0'; };
const er = (e) => e instanceof Error ? e.name : e && e.name ? e.name : String(e);
let on = null;
navigation.onnavigate = (e) => {
  log('navigate', e.navigationType, E(e.destination), 'can', e.canIntercept, e.cancelable, 'user', e.userInitiated, 'hash', e.hashChange, 'info', e.info, 'form', e.formData && [...e.formData], 'dl', e.downloadRequest, 'ua', e.hasUAVisualTransition, 'src', e.sourceElement && e.sourceElement.id, e.signal.aborted, place(), T(), e.isTrusted + ',' + e.bubbles);
  e.signal.addEventListener('abort', () => log('abort', er(e.signal.reason), place()));
  if (on) on(e);
};
navigation.addEventListener('navigatesuccess', (e) => log('success', place(), T(), e.constructor.name));
navigation.onnavigateerror = (e) => log('error', er(e.error), e.message.slice(0, 8), e.constructor.name, place(), T());
navigation.addEventListener('currententrychange', (e) => { log('change', e.navigationType, E(e.from), E(navigation.currentEntry), place(), T(), e.constructor.name); });
addEventListener('popstate', (e) => log('popstate', e.state, place())); addEventListener('hashchange', () => log('hashchange', place()));
const P = (r) => { if (!r) return; log('returned', Object.keys(r), T()); r.committed.then((e) => log('committed', E(e), T()), (e) => log('not committed', er(e))); r.finished.then((e) => log('finished', E(e), T()), (e) => log('not finished', er(e))); };
async function step(name, f, intercept = null, ms = 60) {
  log('--', name); on = intercept;
  try { P(f()); } catch (e) { log('!', er(e)); }
  log('end of script'); Promise.resolve().then(() => log('micro'));
  for (const e of navigation.entries()) if (!e.ondispose) e.ondispose = (ev) => log('dispose', E(e), ev.constructor.name);
  await wait(ms); on = null;
}
const take = (o) => (e) => e.intercept(o);
setTimeout(async () => {
  await wait(100);
  const a = navigation.activation; log('start', all(), T(), String(navigation), a && a.navigationType, a && E(a.entry), a && E(a.from), a && a.entry === navigation.currentEntry);
  log('same', navigation.entries() === navigation.entries(), navigation.entries()[0] === navigation.currentEntry, /^[0-9a-f]{8}-([0-9a-f]{4}-){3}[0-9a-f]{12}$/.test(navigation.currentEntry.key));
  await step('back at the start', () => navigation.back()); await step('forward at the end', () => navigation.forward()); await step('unknown key', () => navigation.traverseTo('x'));
  await step('bad address', () => navigation.navigate('http://[')); await step('javascript:', () => navigation.navigate('javascript:1')); await step('push same', () => navigation.navigate(location.href, { history: 'push' }), (e) => e.preventDefault());
  await step('bad state', () => navigation.navigate('#x', { state: () => 1 })); await step('bad history', () => navigation.navigate('#x', { history: 'x' })); await step('no address', () => navigation.navigate()); await step('update without', () => { navigation.updateCurrentEntry({}); });
  await step('update', () => { navigation.updateCurrentEntry({ state: { a: 1 } }); log(navigation.currentEntry.getState(), navigation.currentEntry.getState() === navigation.currentEntry.getState(), history.state); });
  await step('place', () => navigation.navigate('#a', { state: 1, info: 'i' })); await step('hash', () => { location.hash = 'b'; }); await step('hash replace', () => { location.replace('#c'); });
  await step('push', () => { history.pushState(5, '', '?p'); }); await step('replace', () => { history.replaceState(6, '', '?r'); }); await step('push hash', () => { history.pushState(undefined, '', '#ph'); });
  await step('back', () => navigation.back({ info: 7 })); await step('history.back', () => { history.back(); }); log(all());
  await step('forward twice', () => { P(navigation.forward()); return navigation.forward(); }); await step('to the current', () => navigation.traverseTo(navigation.currentEntry.key));
  await step('push cuts', () => { navigation.traverseTo(navigation.entries()[1].key); }); await step('cut', () => { history.pushState(null, '', '#cut'); }); log(all());
  await step('intercept', () => navigation.navigate('?i1', { state: 's', info: 'i' }), take({ handler: async () => { log('handler', place(), T()); await wait(10); log('handled'); } }));
  await step('intercept without', () => navigation.navigate('?i2'), take()); await step('intercept href', () => { location.href = '?i3'; }, take({ handler() { log('handler'); return wait(5); } }));
  await step('two handlers', () => navigation.navigate('?i4', { history: 'replace' }), (e) => { e.intercept({ handler: async () => log('one') }); e.intercept({ handler: async () => log('two') }); });
  await step('handler fails', () => navigation.navigate('?i5'), take({ handler: async () => { await wait(5); throw new RangeError('no'); } })); await step('handler throws', () => navigation.navigate('?i6'), take({ handler() { throw new RangeError('no'); } }));
  await step('prevented', () => navigation.navigate('#no'), (e) => e.preventDefault()); await step('prevented hash', () => { location.hash = 'no'; }, (e) => e.preventDefault()); await step('prevented push', () => { history.pushState(1, '', '#no'); }, (e) => e.preventDefault()); log(all());
  await step('two at once', () => { P(navigation.navigate('?x1')); return navigation.navigate('?x2'); }, take({ handler: () => wait(10) })); await step('interrupted', () => { P(navigation.navigate('?y1')); setTimeout(() => { location.hash = 'z'; }, 5); }, (e) => { if (!e.hashChange) e.intercept({ handler: () => wait(20) }); });
  await step('stop', () => { P(navigation.navigate('?st')); stop(); }, take({ handler: () => wait(20) }));
  await step('traverse taken', () => navigation.back(), take({ handler: () => wait(5) })); await step('traverse stopped', () => navigation.back(), (e) => e.preventDefault()); await step('history.back stopped', () => { history.back(); }, (e) => e.preventDefault());
  await step('reload taken', () => navigation.reload({ state: 'r', info: 1 }), take({ handler: () => wait(5) })); await step('location.reload taken', () => { location.reload(); }, take({}));
  await step('link', () => { l.click(); }, take({})); await step('link hash', () => { h.click(); }); await step('download', () => { dl.click(); }, (e) => e.preventDefault());
  await step('form get', () => { bg.click(); }, take({})); await step('form post', () => { bp.click(); }, take({})); await step('submit', () => { fp.submit(); }, take({})); await step('other site', () => { location.href = 'http://other.test/x'; }, (e) => { try { e.intercept(); } catch (x) { log(er(x)); } e.preventDefault(); });
  await step('late intercept', () => navigation.navigate('#late'), (e) => { setTimeout(() => { try { e.intercept(); } catch (x) { log('late', er(x)); } try { e.scroll(); } catch (x) { log('scroll', er(x)); } }, 5); });
  i.focus(); scrollTo(0, 500); await step('focus and scroll', () => navigation.navigate('?fs'), take({ handler: async () => { log(document.activeElement.id, scrollY); } })); log(document.activeElement.tagName, scrollY);
  i.focus({ preventScroll: true }); scrollTo(0, 500); await step('manual', () => navigation.navigate('?fm'), take({ focusReset: 'manual', scroll: 'manual' })); log(document.activeElement.tagName, scrollY);
  await step('scroll()', () => navigation.navigate('?fc'), (e) => e.intercept({ handler: async () => { e.scroll(); log(scrollY); try { e.scroll(); } catch (x) { log(er(x)); } } }));
  await step('made', () => { const d = new AbortController(); for (const f of [() => new NavigateEvent('x'), () => new NavigateEvent('x', {}), () => new NavigationHistoryEntry(), () => new Navigation(), () => new NavigationDestination(), () => new NavigationTransition(), () => new NavigationActivation(), () => new NavigationCurrentEntryChangeEvent('x', {})]) try { f(); log('made'); } catch (e) { log(e.name, e.message); }
    const c = new NavigationCurrentEntryChangeEvent('q', { from: navigation.currentEntry, navigationType: 'push' }); log(c.type, c.navigationType, c.from === navigation.currentEntry, c.isTrusted); });
  for (const C of [Navigation, NavigationHistoryEntry, NavigateEvent, NavigationDestination, NavigationTransition, NavigationActivation, NavigationCurrentEntryChangeEvent]) log(C.name, Object.getPrototypeOf(C.prototype).constructor.name, C.length, Object.keys(C.prototype).sort());
  log('ids', ids.size); out.push('end');
}, 300);
