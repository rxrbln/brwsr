// CSS Transitions 1, 3 and CSS Pseudo 4, 4: ::before and ::after have transitions of their own
var out = [];
const sheet = document.head.appendChild(document.createElement('style'));
sheet.textContent = `#a{color:rgb(0,0,0);font-size:10px} #a::before{content:"b";position:absolute;width:10px;opacity:1;transition:width 10s linear,opacity 20s linear,background-color 10s linear}
#a::after{content:"a";display:block;height:10px;margin-left:1em;transition:all 10s linear 1s}
#a.on::before{width:110px;opacity:0} #a.on::after{height:30px;margin-left:3em} #a.red::before{background-color:rgb(200,100,0)}
#a.none::before{content:none} #a.hide::before{display:none} #a.gone{display:none}
#b::before{content:"x";color:inherit;transition:color 10s linear} #b.on{color:rgb(100,0,0)}
#c{width:10px;transition:width 10s linear} #c::before{content:"";display:block;width:50%;height:1px;transition:height 10s linear} #c.on{width:110px} #c.on::before{height:101px}
#d.on::before{content:"n";width:50px;display:block;transition:width 10s linear} @starting-style{#d.on::before{width:10px}}`;
const make = id => { const e = document.body.appendChild(document.createElement('div')); e.id = id; return e; };
const say = (n, ...v) => out.push(n + ': ' + v.join(' | '));
const a = make('a'), b = make('b'), c = make('c'), d = make('d');
const of = (e, p) => getComputedStyle(e, p);
const list = e => e.getAnimations({subtree: true}).map(x => x.effect.pseudoElement + ' ' + x.transitionProperty).sort().join(',');
const at = (e, t) => { for (const x of e.getAnimations({subtree: true})) { x.pause(); x.currentTime = t; } };
const events = [];
for (const t of ['transitionrun', 'transitionstart', 'transitionend', 'transitioncancel']) document.body.addEventListener(t, e => events.push(t.slice(10) + ' ' + e.target.id + e.pseudoElement + ' ' + e.propertyName + ' ' + e.elapsedTime));
const wait = () => new Promise(r => requestAnimationFrame(() => requestAnimationFrame(r)));
const told = n => { say(n, events.sort().join(', ')); events.length = 0; };
(async () => {
  of(a, '::before').width; of(a, '::after').height; say('first', list(a));
  a.className = 'on'; say('on', of(a, '::before').width, of(a, '::before').opacity, of(a, '::after').height, list(a), a.getAnimations().length);
  at(a, 5000); say('5s', of(a, '::before').width, of(a, '::before').opacity, of(a, '::after').height, of(a, '::after').marginLeft);
  const x = a.getAnimations({subtree: true}).find(x => x.transitionProperty == 'width');
  say('object', x.constructor.name, x.effect.target == a, x.effect.pseudoElement, JSON.stringify(x.effect.getKeyframes().map(k => k.width)), x.effect.getTiming().duration);
  a.className = ''; say('back', of(a, '::before').width, list(a)); at(a, 2500); say('back 2.5s', of(a, '::before').width);
  await wait(); told('events');
  a.className = 'red'; of(a, '::before').width; say('red', list(a));
  a.className = 'none'; of(a, '::before').width; say('without content', list(a)); await wait(); told('events');
  a.className = 'on'; say('content again', of(a, '::before').width, list(a));
  a.className = 'red'; of(a, '::before').width; a.className = 'hide'; of(a, '::before').width; say('display none', list(a));
  a.className = 'on'; of(a, '::after').height; say('after again', list(a)); a.className = 'gone'; of(a, '::after').height; say('element gone', list(a));
  await wait(); told('events');
  b.className = 'on'; say('inherited', of(b, '::before').color, of(b).color, list(b)); at(b, 5000); say('5s', of(b, '::before').color);
  c.className = 'on'; of(c, '::before').height; say('both', list(c)); at(c, 5000); say('5s', of(c).width, of(c, '::before').width, of(c, '::before').height, c.offsetHeight);
  d.className = 'on'; say('starting', of(d, '::before').width, list(d)); at(d, 5000); say('5s', of(d, '::before').width);
  await wait(); told('events');
  d.remove(); await wait(); told('removed');
  // What a pseudo element inherits from a moving element; ends that are not shown
  sheet.textContent = `#e{font-size:10px;color:rgb(0,0,0);transition:font-size 10s linear,color 10s linear,visibility 10s linear} #e::before{content:"";display:inline-block;width:1em;height:1px} #e::after{content:"";color:rgb(0,0,0);transition:color 20s linear}
    #e.on{font-size:30px;color:rgb(200,0,0);visibility:hidden}  #e.on::after{color:rgb(0,200,0)} #f::before{content:"";display:block;height:7px;transition:display 10s allow-discrete,opacity 10s linear} #f.on::before{display:none;opacity:0}`;
  const e = make('e'), f = make('f'); of(e, '::before').width; of(f, '::before').opacity;
  e.className = f.className = 'on'; of(e, '::before').width;
  say('inheriting', list(e)); at(e, 5000); say('5s', of(e).fontSize, of(e, '::before').fontSize, of(e, '::before').width, of(e, '::before').color, of(e, '::after').color, of(e, '::after').fontSize, of(e, '::before').visibility);
  say('still shown', of(f, '::before').display, list(f)); at(f, 5000); say('5s', of(f, '::before').display, of(f, '::before').opacity, f.offsetHeight);
  for (const x of f.getAnimations({subtree: true})) x.finish(); await wait(); say('gone', of(f, '::before').display, f.offsetHeight, list(f));
  e.remove(); f.remove(); await wait(); events.length = 0;
  sheet.textContent = `#h{color:rgb(0,0,0);transition:color 10s linear} #h::before,#h b{content:"";color:rgb(0,0,0)} #h.on{color:rgb(100,0,0)}
    #i{opacity:1;height:5px;transition:display 10s allow-discrete,opacity 10s linear} #i::before{content:"x"} #i.on{display:none;opacity:0}
    @keyframes f{from{font-size:10px}to{font-size:30px}} #j::after{content:"";display:inline-block;width:2em} #j.on{animation:f 10s linear}`;
  const h = make('h'), i = make('i'), j = make('j'), hb = h.appendChild(document.createElement('b')); of(h).color; of(i).opacity; of(j).fontSize;
  h.className = i.className = j.className = 'on'; of(h).color; for (const e of [h, i, j]) at(e, 5000);
  say('same color of its own', of(h).color, of(h, '::before').color, of(hb).color); say('element that goes', of(i).display, of(i).opacity, of(i, '::before').content, of(i, '::before').display);
  say('animation around', of(j).fontSize, of(j, '::after').fontSize, of(j, '::after').width);
  h.remove(); i.remove(); j.remove(); await wait(); events.length = 0;
  // All others
  sheet.textContent = `.p::marker,.p::placeholder,.p::file-selector-button,.p::backdrop,.p::first-letter{color:rgb(0,0,0);transition:color 10s linear}
    .p.on::marker,.p.on::placeholder,.p.on::file-selector-button,.p.on::backdrop,.p.on::first-letter{color:rgb(100,0,0)}
    @keyframes k{from{color:rgb(0,0,0)}to{color:rgb(0,0,200)}} .k::marker,.k::placeholder,.k::file-selector-button,.k::backdrop,.k::first-letter{animation:k 10s linear}`;
  for (const [tag, type, pseudo] of [['li', '', '::marker'], ['input', 'text', '::placeholder'], ['textarea', '', '::placeholder'], ['input', 'file', '::file-selector-button'], ['dialog', '', '::backdrop'], ['p', '', '::first-letter']]) {
    const e = document.body.appendChild(document.createElement(tag)); e.className = 'p'; if (type) e.type = type; e.placeholder = 'x';
    if (tag == 'li' || tag == 'p') e.textContent = 'x'; if (tag == 'dialog') e.showModal();
    const s = of(e, pseudo), l = []; s.color;
    for (const n of s.color && /marker|drop/.test(pseudo) ? ['p on', 'k'] : ['p on']) { // the others of Chromium do not find the keyframes
       if (n == 'k') { e.className = ''; s.color; } e.className = n; s.color; l.push(list(e), e.getAnimations({subtree: true}).map(x => x.animationName).join()); at(e, 5000); l.push(s.color); }
    say(tag + pseudo, ...l); e.remove();
  }
  await wait(); events.length = 0;
  sheet.textContent = '#a::before{content:"b";display:block;width:10px;transition:width 20ms linear} #a.on::before{width:20px}';
  a.className = ''; of(a, '::before').width; await wait(); events.length = 0; a.className = 'on'; of(a, '::before').width;
  await new Promise(r => a.addEventListener('transitionend', r)); await wait(); told('to the end'); say('end', of(a, '::before').width, list(a));
  for (const e of [a, b, c]) e.remove(); sheet.remove();
  out.push('end');
})();
