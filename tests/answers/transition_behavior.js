// transition-behavior: discrete values change in the middle, and display: none waits for the end
var out = [];
(async () => {
  const root = document.body.appendChild(document.createElement('div'));
  const probe = root.appendChild(document.createElement('p'));
  for (const v of ['normal', 'allow-discrete', 'normal, allow-discrete', 'ALLOW-DISCRETE', 'discrete', 'allow-discrete normal', '']) {
    probe.style.cssText = ''; probe.style.transitionBehavior = v;
    out.push('value ' + v + ': ' + probe.style.transitionBehavior + ' / ' + getComputedStyle(probe).transitionBehavior);
  }
  for (const v of ['opacity 1s allow-discrete', 'allow-discrete display 1s ease-in 2s, left 1s normal', 'all', 'allow-discrete', 'opacity 1s allow-discrete normal', 'none']) {
    probe.style.cssText = ''; probe.style.transition = v;
    out.push('shorthand ' + v + ': ' + probe.style.transition + ' / ' + probe.style.transitionBehavior + ' / ' + getComputedStyle(probe).transition + ' / ' + probe.style.length);
  }
  probe.style.cssText = 'transition: opacity 1s; transition-behavior: allow-discrete';
  out.push('text: ' + probe.style.cssText);
  // What starts, and what it shows on the way: `from` and `to` are styles of the same element
  const events = [];
  const way = (name, from, to, props, list = 'all 100s linear allow-discrete') => {
    root.innerHTML = '<div><b>in<i>side</i></b></div>';
    const e = root.firstChild, s = getComputedStyle(e);
    e.style.cssText = from; s.opacity;
    e.style.transition = list; s.opacity;
    e.style.cssText += ';' + to;
    const line = [], show = (at) => line.push(at + ' ' + props.map((p) => s.getPropertyValue(p)).join(' ') + ' ' + (e.offsetHeight > 0) + ' ' + (e.querySelector('i').offsetWidth > 0));
    show('start');
    const a = e.getAnimations().sort((x, y) => x.transitionProperty < y.transitionProperty ? -1 : 1);
    line.unshift(a.map((x) => x.transitionProperty).join());
    for (const t of [40000, 60000, 75000]) { for (const x of a) x.currentTime = t; show(t / 1000); }
    for (const x of a) x.finish();
    show('end');
    line.push(e.getAnimations().length);
    out.push(name + ': ' + line.join(' | '));
  };
  way('hide', 'opacity:1', 'opacity:0;display:none', ['display', 'opacity']);
  way('hide, normal', 'opacity:1', 'opacity:0;display:none', ['display', 'opacity'], 'all 100s linear');
  way('hide, not listed', 'opacity:1', 'opacity:0;display:none', ['display', 'opacity'], 'opacity 100s linear allow-discrete');
  way('hide, listed', 'opacity:1', 'opacity:0;display:none', ['display', 'opacity'], 'opacity 100s linear, display 100s linear allow-discrete');
  way('hide, behavior of the other', 'opacity:1', 'opacity:0;display:none', ['display', 'opacity'], 'opacity 100s linear allow-discrete, display 100s linear');
  way('hide, no time', 'opacity:1', 'opacity:0;display:none', ['display', 'opacity'], 'opacity 100s linear, display 0s allow-discrete');
  way('show', 'opacity:0;display:none', 'opacity:1;display:block', ['display', 'opacity']);
  way('block to flex', 'display:block', 'display:flex', ['display']);
  way('block to flex, normal', 'display:block', 'display:flex', ['display'], 'all 100s linear');
  way('width to auto', 'width:100px', 'width:min-content', ['opacity'], 'width 100s linear');
  way('shadow inset', 'box-shadow:0 0 1px red', 'box-shadow:inset 0 0 1px red', ['box-shadow']);
  way('shadow inset, normal', 'box-shadow:0 0 1px red', 'box-shadow:inset 0 0 1px red', ['box-shadow'], 'all 100s linear');
  // Shown again on the way out
  root.innerHTML = '<div style="transition:opacity 100s linear,display 100s allow-discrete"><b>x</b></div>';
  { const e = root.firstChild, s = getComputedStyle(e), line = [];
    s.opacity; e.style.opacity = '0'; e.style.display = 'none'; line.push(s.display, e.getAnimations().length);
    e.style.opacity = '1'; e.style.display = ''; line.push(s.display, e.getAnimations().map((a) => a.transitionProperty).sort().join());
    e.style.display = 'none'; line.push(s.display, e.firstChild.offsetWidth > 0); e.firstChild.style.width = '5px'; line.push(s.display, e.firstChild.offsetWidth > 0);
    e.style.transition = 'none'; line.push(s.display, e.offsetWidth, e.firstChild.offsetWidth, e.getAnimations().length);
    out.push('back: ' + line.join(' | ')); }
  // The events, and the end by itself
  root.innerHTML = '<div style="transition:display .05s allow-discrete"><b>x</b></div>';
  { const e = root.firstChild, s = getComputedStyle(e);
    for (const t of ['transitionrun', 'transitionstart', 'transitionend', 'transitioncancel']) e.addEventListener(t, (ev) => events.push(t + ' ' + ev.propertyName + ' ' + s.display));
    s.opacity; e.style.display = 'none'; s.display;
    for (let i = 0; i < 200 && !events.some((x) => x.startsWith('transitionend')); ++i) await new Promise(requestAnimationFrame);
    out.push('events: ' + events.join(' | ') + ' | ' + s.display + ' ' + e.firstChild.offsetWidth); }
  root.remove();
  out.push('end');
})().catch((e) => out.push('broken ' + e));
