// Web Animations 1, 4.4: animations of the styles wait for the next frame, too
var out = [];
const sheet = document.head.appendChild(document.createElement('style'));
sheet.textContent = '@keyframes k{from{width:0px}to{width:100px}} .a{animation:k 100s linear} .p{animation:k 100s linear -50s paused} .t{width:0px;transition:width 100s linear} .t.on{width:100px}';
const make = c => { const e = document.body.appendChild(document.createElement('div')); e.className = c; return e; };
const say = (n, ...v) => out.push(n + ': ' + v.join(' | '));
const frame = () => new Promise(r => requestAnimationFrame(() => r()));
const state = a => [a.pending, a.startTime === null ? null : typeof a.startTime, a.currentTime === null ? null : a.currentTime < 1000 ? 'begins' : a.currentTime, a.playState].join(' ');
(async () => {
  const list = [['animation', make('a')], ['paused', make('p')]], t = make('t'); getComputedStyle(t).width; t.className = 't on'; list.push(['transition', t]);
  const all = list.map(([n, e]) => [n, e.getAnimations()[0]]);
  for (const [n, a] of all) say(n, state(a));
  let ready = 0; for (const [n, a] of all) a.ready.then(x => { ready += x === a; });
  await frame(); await frame(); await frame();
  for (const [n, a] of all) say(n + ' later', state(a), ready);
  list[0][1].style.animationPlayState = 'paused'; say('paused by the style', state(all[0][1])); await frame(); await frame(); say('later', state(all[0][1]));
  list[0][1].style.animationPlayState = 'running'; say('running again', state(all[0][1])); await frame(); await frame(); say('later', state(all[0][1]));
  const e = make('a'), a = e.getAnimations()[0]; a.pause(); say('pause() at once', state(a)); await a.ready; say('ready', state(a)); a.play(); say('play()', state(a)); await a.ready; say('ready', state(a));
  const f = make('a'), b = f.getAnimations()[0]; b.currentTime = 30000; say('a time at once', state(b), getComputedStyle(f).width); await b.ready; say('ready', b.pending, b.currentTime >= 30000 && b.currentTime < 31000);
  // The time by a script leaves the state to the style, play() and pause() take it
  for (const [n, act] of [['a time', a => { a.currentTime = 30000; }], ['a rate', a => { a.playbackRate = 2; a.currentTime = 30000; }], ['play()', a => { a.currentTime = 30000; a.play(); }], ['a start', a => { a.startTime = document.timeline.currentTime - 30000; }]]) {
    const e = make('a'), a = e.getAnimations()[0], about = () => Math.round(a.currentTime / 1000); await a.ready; act(a); if (a.pending) await a.ready;
    e.style.animationPlayState = 'paused'; const l = [a.playState]; await frame(); await frame(); l.push(a.playState, about(), Math.round(parseFloat(getComputedStyle(e).width)));
    e.style.animationPlayState = 'running'; l.push(a.playState); await frame(); await frame(); l.push(a.playState, about(), Math.round(parseFloat(getComputedStyle(e).width))); say(n + ', then the style', ...l); e.remove();
  }
  const g = make('a'), c = g.getAnimations()[0]; c.startTime = document.timeline.currentTime - 20000; say('a start at once', c.pending, Math.round(c.currentTime / 1000), c.playState);
  const h = make('a'), x = h.getAnimations()[0], failed = x.ready.catch(e => e.name); h.className = ''; h.getAnimations(); await frame(); await frame(); say('taken away', x.pending, x.startTime, x.currentTime, await Promise.race([failed, frame().then(frame).then(() => 'nothing')]));
  const i = make('a'), y = i.getAnimations()[0]; y.finish(); say('finish() at once', y.pending, y.playState, y.currentTime); const j = make('a'), z = j.getAnimations()[0]; z.playbackRate = 2; say('a rate at once', state(z));
  for (const e of [...document.querySelectorAll('.a,.p,.t'), h]) e.remove();
  sheet.remove();
  out.push('end');
})();
