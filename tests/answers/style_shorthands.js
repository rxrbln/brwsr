// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
// CSSOM 6.7.2: shorthands in `style` are their longhands, and come back as the shortest text that says the same
var out = [];
(() => {
  const V = {
    margin: ['auto', '1px auto', '1px 1px 1px 1px', '1px 2px 1px', 'inherit', '1PX 2Em'], padding: ['1px 2px 3px'], inset: ['0 auto'], 'scroll-margin': ['1px'], 'margin-block': ['1px 2px', 'auto'], 'padding-inline': ['1px'],
    border: ['0', 'solid', 'red', '1px solid', 'medium none', '2px dashed rgb(1,2,3)', 'initial'], 'border-top': ['0', 'medium', '2px dotted blue'], 'border-width': ['1px 2px'], 'border-style': ['solid dotted'], 'border-color': ['red red', 'red blue'],
    'border-block': ['none', '1px solid red'], 'border-inline-start': ['1px solid red'], 'border-radius': ['1px', '1px 2px 3px', '1px / 1px', '50% / 10%', '1px 2px / 3px'], 'border-image': ['none', 'url(a) 1', 'url(a) 1 2 fill round stretch', 'url(a) 100% / 1 / 0 stretch'],
    background: ['none', 'red', 'transparent', 'url(a) center', 'url(a) no-repeat center / cover', 'linear-gradient(red, blue) 0 0', 'repeat-x', 'border-box', 'padding-box border-box', 'fixed', 'left top', 'right 10px bottom 5px', 'RGB(1,2,3) url(x) 50%', '0 0 / auto', 'inherit'],
    'background-position': ['center', '0 0', 'right 1px top 2px', '1px, 2px 3px'], mask: ['none', 'url(a) center / contain no-repeat', 'url(a) content-box', 'url(a) exclude luminance'], 'mask-position': ['left', 'right 3px bottom 4px', 'center, 5% 6%', '0 0', 'inherit'],
    font: ['12px a', 'italic 12px/1.5 a, b', 'bold 1em serif', 'condensed 12px a', 'menu'], 'font-synthesis': ['none', 'weight style'],
    'list-style': ['none', 'square', 'inside', 'none inside', 'url(a) square outside', 'none none', '"x"'], outline: ['0', 'solid', 'red', '1px solid red'], columns: ['auto', '2', '10px', 'auto 2', '2 auto'], 'column-rule': ['1px solid red'],
    'text-decoration': ['none', 'underline overline', 'underline 2px', 'line-through dotted from-font', 'underline red wavy'], 'text-wrap': ['nowrap', 'balance', 'nowrap pretty'], 'white-space': ['normal', 'pre', 'pre-wrap', 'nowrap', 'preserve nowrap'],
    flex: ['none', 'auto', '1', '1 1', '1 2 3px', '3px', '2 content', 'initial'], 'flex-flow': ['row', 'wrap', 'column wrap', 'row nowrap'], gap: ['1px 1px', 'normal 1px'], overflow: ['auto', 'hidden auto'], 'overscroll-behavior': ['contain auto'],
    'place-content': ['normal', 'center start'], 'place-items': ['center legacy', 'start end'], 'place-self': ['center end'],
    'grid-row': ['1', 'span 2', 'a', '1 / auto', 'a / a', 'a / b'], 'grid-area': ['a', '1 / 2', '1 / 2 / 3', 'a / b / a / b', '1 / auto / auto / auto'], 'grid-template': ['none', '"a b" "c d"', '"a b" 10px "c d" 20px / 1fr 2fr', '[x] "a" 10px [y]', '1fr / repeat(2, 1fr)'],
    grid: ['none', 'auto-flow dense 10px / 1fr', '1fr / auto-flow', '"a" 1fr / 1fr', '10px / 20px'],
    animation: ['a 1s', 'none', 'ease', 'a 1s, b 2s ease-in', 'x infinite', 'paused 1s linear a', 'a 1s steps(2, end) 0s'], 'animation-range': ['cover', 'entry 10% exit 20%', 'cover 0% cover 100%'],
    transition: ['none', 'all', '1s', 'width 1s, height 2s linear', 'all 1s ease-in 0s', 'opacity .2s', '--x 1s', 'display 1s allow-discrete, left 2s'],
    container: ['a', 'a / normal', 'a / inline-size'], 'contain-intrinsic-size': ['auto 1px', 'auto 1px auto 2px'], 'text-box': ['normal', 'trim-both cap alphabetic'], '-webkit-text-stroke': ['1px red', '0'], marker: ['none'],
    'scroll-timeline': ['--a', '--a block, --b x'], 'view-timeline': ['--a 1px'], 'position-try': ['most-width flip-block'], 'page-break-after': ['always'],
  };
  const fresh = (css) => { const e = document.createElement('i'); e.style.cssText = css; return e; };
  for (const n in V) for (const v of V[n]) {
    const s = fresh(n + ':' + v).style, text = s.cssText;
    // Lists of names are sorted: a text does not say in which order a shorthand got its parts
    const parts = [...s].filter((k) => !/^(font-variant|font-size-adjust)/.test(k)).sort().map((k) => k + '=' + s.getPropertyValue(k));
    out.push(n + ': ' + v + ' | ' + text + ' | ' + parts.join('; ') + (fresh(text).style.cssText === text ? '' : ' | not stable: ' + fresh(text).style.cssText));
  }
  // `name:value`, `name:value:important`, or `-name` to remove it
  const P = (css, ...ops) => {
    const e = document.createElement('i'), t = [];
    e.setAttribute('style', css);
    for (const op of ops) {
      const [n, v, prio] = op.split(':');
      v === undefined ? e.style.removeProperty(n.slice(1)) : e.style.setProperty(n, v, prio || '');
      t.push(e.getAttribute('style'));
    }
    out.push(css + ' > ' + ops.join(', ') + ' | ' + t.join(' | '));
  };
  P('margin:1px', 'margin-top:2px'); P('margin:1px', '-margin-top'); P('margin:1px', '-margin'); P('margin-top:1px;color:red', 'margin:2px'); P('color:red;margin:1px;width:2px', 'margin:3px', 'margin-left:4px');
  P('margin-top:1px', 'margin-right:1px', 'margin-bottom:1px', 'margin-left:1px', 'margin-left:2px'); P('left:1px;top:2px', 'right:3px', 'bottom:4px', 'left:5px'); P('top:1px;left:1px;right:1px;bottom:1px', 'width:1px');
  P('border:1px solid red', 'border-top:0'); P('border:1px solid red', 'border-color:blue', 'border-width:2px', '-border-top-width'); P('border-top:1px solid red', 'border-width:2px'); P('border:1px solid red', '-border'); P('border:1px solid red', 'border-image-source:none'); P('border:1px solid red', 'border-radius:2px');
  P('background:red', 'background-image:url(a)', 'background-position:1px 2px', '-background-color'); P('background:url(a)', 'background-color:blue'); P('background-color:red', 'background-image:none'); P('background:red', 'background:none');
  P('margin:var(--a)', 'margin:1px'); P('margin:var(--a) 1px', 'padding:var(--b)'); P('margin:1px !important', 'margin-top:2px'); P('margin:1px', 'margin-top:2px:important'); P('margin:1px', 'margin:2px:important');
  P('margin-top:1px;margin-block-start:2px', 'margin-top:3px'); P('margin-block-start:2px;margin-top:1px', 'margin-block-start:3px'); P('margin-block-start:2px;margin:1px', 'margin-block-start:3px'); P('margin:1px;margin-inline:2px', 'margin:3px');
  P('font-size:12px;font-family:a', 'line-height:1'); P('overflow:hidden', 'overflow-x:auto'); P('flex:1', 'flex-grow:2', 'flex-basis:auto', '-flex-shrink'); P('flex-grow:1;flex-shrink:1', 'flex-basis:0%'); P('transition:width 1s', 'transition-duration:2s'); P('transition-property:a,b', 'transition-duration:1s'); P('animation:a 1s', 'animation-name:b', 'animation-play-state:paused');
  P('color:red;;foo:bar;width:1px', 'height:2px'); P('COLOR:Red;WIDTH:1PX', 'height:1px'); P('/*x*/color:red', 'width:1px'); P('color:red;color:blue', 'width:1px'); P('foo:bar', '-foo'); P('color:red', 'color:zzz'); P('color:#f00', 'color:#f00'); P('margin: 1px', 'margin:1px');
  P('inset:1px', 'top:2px', '-left'); P('gap:1px 2px', 'row-gap:2px'); P('grid-area:1 / 2 / 3 / 4', 'grid-row-start:5'); P('grid-row:1 / 2', 'grid-column:3 / 4'); P('grid-template-rows:1px;grid-template-columns:2px', 'grid-template-areas:none'); P('list-style:none', 'list-style-type:disc'); P('text-decoration:underline', 'text-decoration-color:red'); P('outline:1px solid', 'outline-width:2px');
  P('white-space:nowrap', 'text-wrap-mode:wrap'); P('text-wrap:balance', 'white-space:pre'); P('padding-block:1px;padding-inline:1px', 'padding-left:2px'); P('--a:1;color:red', '--b: 2 '); P('margin:inherit', 'margin-top:1px'); P('margin-top:inherit;margin-right:inherit;margin-bottom:inherit', 'margin-left:initial'); P('word-wrap:normal', 'overflow-wrap:anywhere');
  const e = fresh('margin: 1px 2px; font: bold 12px a; background: red'), s = e.style;
  out.push([s.margin, s.marginTop, s.fontWeight, s.font, s.backgroundColor, s.backgroundImage, s.background, 'marginLeft' in s, s.length > 20].join(' | '));
  e.setAttribute('style', 'margin:var(--m);margin-left:1px');
  out.push([s.margin, s.marginTop === '', s.marginLeft, s.length].join(' | '));
  s.cssText = 'padding:3px;padding-top:4px';
  out.push([s.padding, s.length, s.getPropertyPriority('padding'), e.getAttribute('style')].join(' | '));
  s.setProperty('padding', '1px', 'important');
  out.push([s.padding, s.getPropertyPriority('padding'), s.getPropertyPriority('padding-left')].join(' | '));
})();
