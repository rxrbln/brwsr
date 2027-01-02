// What Chromium does against the standard after later changes of the styles is in test_animations.cc.
// CSS Animations 2, 4 and CSS Transitions 2, 5: what script changes in the effect of an animation of the styles is what is shown
var out = [];
const sheet = document.head.appendChild(document.createElement('style'));
sheet.textContent = '@keyframes k{from{width:0px}to{width:100px}} @keyframes o{from{opacity:0}to{opacity:1}} .a{width:7px;height:10px;animation:k 10s linear} .t{width:0px;height:10px;transition:width 10s linear} .t.on{width:100px}';
const events = [];
for (const t of ['animationstart', 'animationiteration', 'animationend', 'animationcancel', 'transitionrun', 'transitionstart', 'transitionend', 'transitioncancel']) document.addEventListener(t, e => events.push(t + ' ' + e.target.className + ' ' + e.elapsedTime));
const make = c => { const e = document.body.appendChild(document.createElement('div')); e.className = c; return e; };
const animation = () => { const e = make('a'); getComputedStyle(e).width; const a = e.getAnimations()[0]; a.pause(); a.currentTime = 5000; return [e, a, getComputedStyle(e)]; };
const transition = () => { const e = make('t'), s = getComputedStyle(e); s.width; e.className = 't on'; s.width; const a = e.getAnimations()[0]; a.pause(); a.currentTime = 5000; return [e, a, s]; };
const wait = () => new Promise(r => requestAnimationFrame(() => requestAnimationFrame(r)));
const say = (n, ...v) => out.push(n + ': ' + v.join(' | '));
const time = a => { const t = a.effect.getTiming(); return [t.delay, t.endDelay, t.fill, t.iterationStart, t.iterations, t.duration, t.direction, t.easing].join(' '); };
(async () => {
  for (const [kind, start] of [['animation', animation], ['transition', transition]]) {
    for (const t of [{duration: 20000}, {iterations: 2, duration: 4000}, {direction: 'reverse', duration: 20000}, {iterations: 3, direction: 'alternate', duration: 4000}, {easing: 'steps(2, start)'}, {delay: 1000}, {delay: 6000, fill: 'none'}, {delay: 6000, fill: 'both'},
      {iterationStart: .25}, {duration: 4000}, {duration: 4000, fill: 'forwards'}, {duration: 4000, endDelay: 2000, fill: 'forwards'}]) {
      const [e, a, s] = start(); a.effect.updateTiming(t);
      say(kind + ' ' + JSON.stringify(t), s.width, time(a), a.playState, a.currentTime, e.getAnimations().length); e.remove();
    }
    { const [e, a, s] = start(); a.effect.setKeyframes({width: ['100px', '200px'], height: ['10px', '30px']}); say(kind + ' other keyframes', s.width, s.height, a.effect.getKeyframes().length); e.remove(); }
    if (kind == 'animation') { const [e, a, s] = start(); a.effect.composite = 'add'; say(kind + ' added', s.width, a.effect.composite); e.remove(); }
    { const [e, a, s] = start(), old = a.effect; a.effect = null; say(kind + ' without effect', s.width, a.playState, e.getAnimations().length, old.target === e);
      a.effect = new KeyframeEffect(e, {width: ['200px', '400px']}, 20000); say('another effect', s.width, a.playState, e.getAnimations().length); a.effect = old; say('the old one', s.width, a.playState); e.remove(); }
    { const [e, a, s] = start(), o = make('o'); o.style.width = '9px'; a.effect.target = o; say(kind + ' on another', s.width, getComputedStyle(o).width, e.getAnimations().length, o.getAnimations().length); a.effect.target = e; say('back', s.width, getComputedStyle(o).width); e.remove(); o.remove(); }
  }
  // Styles that change afterwards
  { const [e, a, s] = animation(); a.effect.updateTiming({duration: 20000}); e.style.animationIterationCount = '3'; e.style.animationDuration = '5s'; e.style.animationDelay = '1s'; say('styles afterwards', time(a));
    e.style.animationPlayState = 'running'; say('state', a.playState); e.style.animationName = 'o'; say('another name', s.width, e.getAnimations()[0] !== a); e.remove(); }
  { const [e, a, s] = animation(); e.style.animationDuration = '20s'; say('by style', s.width, time(a)); e.style.animationDirection = 'reverse'; say('and direction', s.width, time(a)); e.remove(); }
  await wait(); events.length = 0;
  // Events go by the new times
  { const e = make('a'); e.style.height = '1px'; getComputedStyle(e).width; const a = e.getAnimations()[0]; a.effect.updateTiming({duration: 20, iterations: 2}); await a.finished; await wait(); say('events', [...events].filter(x => !/iteration/.test(x)).join(', '), getComputedStyle(e).width, e.getAnimations().length); events.length = 0; e.remove(); }
  { const e = make('t'), s = getComputedStyle(e); s.width; e.className = 't on'; s.width; const a = e.getAnimations()[0]; a.effect.updateTiming({duration: 20}); await a.finished; await wait(); say('events', events.join(', '), s.width, e.getAnimations().length); events.length = 0; e.remove(); }
  { const e = make('t'), s = getComputedStyle(e); s.width; e.className = 't on'; s.width; const a = e.getAnimations()[0]; await wait(); a.effect = null; await wait(); say('events without effect', events.join(', '), s.width, e.getAnimations().length); events.length = 0; e.remove(); }
  sheet.remove();
  out.push('end');
})();
