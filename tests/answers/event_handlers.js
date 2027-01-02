var out = [];
(async () => {
  const t = async (n, f) => { let r; try { r = await f(); } catch (e) { r = '! ' + e.name; } out.push(n + ' ' + JSON.stringify(r)); };
  const frame = document.createElement('iframe'); frame.srcdoc = '<p>x</p>';
  await new Promise((f) => { frame.onload = f; document.body.append(frame); });
  const w = frame.contentWindow, div = (html = '') => { const d = document.createElement('div'); d.innerHTML = html; document.body.append(d); return d; };
  // A property is a handler only if the interface has it
  const names = ['click', 'Click', 'foo', 'fullscreenchange', 'DOMContentLoaded', 'hashchange', 'storage', 'message', 'focusin', 'focusout', 'visibilitychange', 'readystatechange', 'wheel', 'beforetoggle', 'toggle',
    'webkitfullscreenchange', 'selectionchange', 'rejectionhandled', 'offline', 'transitionend', 'webkitTransitionEnd', 'pointermove'];
  for (const [n, o] of [['window', window], ['frame', w], ['document', document], ['document of frame', w.document], ['element', div()], ['svg', document.createElementNS('http://www.w3.org/2000/svg', 'g')],
    ['math', document.createElementNS('http://www.w3.org/1998/Math/MathML', 'mi')], ['target', new EventTarget()]]) {
    const ran = [], known = names.filter((k) => 'on' + k in o);
    for (const k of names) { o['on' + k] = () => { ran.push(k); }; o.dispatchEvent(new Event(k)); }
    await t(n, () => [known, ran]);
    for (const k of names) o['on' + k] = null;
  }
  // Attributes
  window.ran = [];
  await t('attributes', () => { const d = div('<b onclick="ran.push(1)" onfoo="ran.push(2)" onfocusin="ran.push(3)" onhashchange="ran.push(4)" onbeforetoggle="ran.push(5)" onfullscreenchange="ran.push(6)"></b>').firstChild;
    for (const k of ['click', 'foo', 'focusin', 'hashchange', 'beforetoggle', 'fullscreenchange']) d.dispatchEvent(new Event(k)); return ran.splice(0); });
  await t('taken away', () => { const d = div('<b onclick="ran.push(1)"></b>').firstChild; d.onclick = null; d.click(); d.setAttribute('onclick', 'ran.push(2)'); d.click(); d.onclick = {}; d.click(); return [ran.splice(0), typeof d.onclick]; });
  await t('own property', () => { const d = div(); Object.defineProperty(d, 'onclick', { value: () => ran.push(1) }); d.click(); return ran.splice(0); });
  await t('of body', () => { const b = document.body; b.setAttribute('onfocus', 'ran.push(event.target === window)'); b.setAttribute('onclick', 'ran.push(this === document.body)');
    for (const k of ['focus', 'click']) { b.dispatchEvent(new Event(k)); window.dispatchEvent(new Event(k)); } b.removeAttribute('onfocus'); b.removeAttribute('onclick'); return ran.splice(0); });
  await t('order', () => { const d = div('<b onclick="ran.push(1)"></b>').firstChild; d.addEventListener('click', () => ran.push(2)); d.onclick = () => ran.push(3); d.click(); d.onclick = null; d.onclick = () => ran.push(4); d.click(); return ran.splice(0); });
  await t('touch', () => { const b = div('<b ontouchstart="ran.push(1)" ontouchmove="ran.push(2)" onmousewheel="ran.push(3)"></b>').firstChild;
    for (const k of ['touchstart', 'touchmove', 'mousewheel']) b.dispatchEvent(new Event(k)); return ['ontouchstart' in window, 'onmousewheel' in window, ran.splice(0)]; });
  await t('of window', () => { Object.defineProperty(window, 'onpointermove', { configurable: true, get() { ran.push('asked'); return () => ran.push('of getter'); } });
    window.dispatchEvent(new Event('pointermove')); delete window.onpointermove; const b = document.body; b.setAttribute('onblur', 'ran.push(1)'); window.dispatchEvent(new Event('blur')); window.onblur = null;
    window.dispatchEvent(new Event('blur')); b.setAttribute('onblur', 'ran.push(2)'); window.dispatchEvent(new Event('blur')); b.removeAttribute('onblur'); b.onhashchange = () => ran.push(3); window.dispatchEvent(new Event('hashchange')); return ran.splice(0); });
  // The older names of events, for who does not listen for the present ones
  const style = document.createElement('style'); style.textContent = '@keyframes k { to { left: 1px } } .k { animation: k 40ms 2 }'; document.head.append(style);
  const run = (f) => new Promise((done) => { const d = div('<b></b>'), b = d.firstChild, l = []; f(d, b, (x) => (e) => l.push(x + ' ' + e.type + ' ' + e.eventPhase)); b.className = 'k'; setTimeout(() => { d.remove(); done(l); }, 400); });
  await t('older', () => run((d, b, on) => { for (const k of ['Start', 'Iteration', 'End']) b.addEventListener('webkitAnimation' + k, on('b')); }));
  await t('both', () => run((d, b, on) => { b.addEventListener('webkitAnimationEnd', on('old')); b.addEventListener('animationend', on('new')); }));
  await t('each element', () => run((d, b, on) => { b.addEventListener('animationend', on('b')); d.addEventListener('webkitAnimationEnd', on('d')); d.addEventListener('webkitAnimationEnd', on('d capture'), true); }));
  await t('other phase', () => run((d, b, on) => { d.addEventListener('webkitAnimationEnd', on('old'), true); d.addEventListener('animationend', on('new')); }));
  await t('handlers', () => run((d, b, on) => { b.onwebkitanimationend = on('old'); d.onanimationend = on('new'); d.onwebkitanimationend = on('never'); }));
  await t('handler and listener', () => run((d, b, on) => { b.onanimationend = on('new'); b.addEventListener('webkitAnimationEnd', on('old')); }));
  await t('window', () => run((d, b, on) => { window.addEventListener('webkitAnimationEnd', on('w'), { once: true }); }));
  await t('by script', () => { const d = div(), l = []; d.addEventListener('webkitAnimationEnd', () => l.push(1)); d.dispatchEvent(new AnimationEvent('animationend')); return l; });
  await t('transition', () => new Promise((done) => { const d = div(), l = []; d.style.cssText = 'opacity: 1; transition: opacity 40ms'; getComputedStyle(d).opacity; d.addEventListener('webkitTransitionEnd', (e) => l.push(e.type, e.propertyName)); d.style.opacity = 0; setTimeout(() => done(l), 300); }));
  out.push('end');
})();
