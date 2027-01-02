// getKeyframes() of an animation by styles has computed values and both ends; its object follows the style until a script takes it over
var out = [];
{
const sh=document.createElement('style');document.head.append(sh);
const t=(n,css)=>{sh.textContent=css;const d=document.body.appendChild(document.createElement('div'));d.className='a';out.push(n+': '+d.getAnimations()[0].effect.getKeyframes().map(k=>JSON.stringify(Object.fromEntries(Object.entries(k).sort()))).join());d.remove()};
t('to only','@keyframes k{to{width:20px}} .a{width:5px;animation:k 9s}');
t('from only','@keyframes k{from{width:20px}} .a{width:5px;animation:k 9s ease-in}');
t('middle','@keyframes k{50%{width:20px;margin-left:3px}} .a{width:5px;animation:k 9s}');
t('partly','@keyframes k{from{width:1px}50%{opacity:.5}to{width:9px;opacity:0}} .a{width:5px;animation:k 9s}');
t('partly with easing','@keyframes k{from{width:1px;animation-timing-function:linear}to{width:9px;opacity:0}} .a{animation:k 9s}');
t('partly with composition','@keyframes k{from{width:1px;animation-composition:add}to{width:9px;opacity:0}} .a{animation:k 9s}');
t('logical','@keyframes k{to{margin-inline-start:3px}} .a{animation:k 9s}');
t('whole','@keyframes k{from{width:1em}to{width:2em}} .a{animation:k 9s}');
{sh.textContent='@keyframes k{to{width:20px}} .a{animation:k 9s}';const d=document.body.appendChild(document.createElement('div'));d.className='a';const a=d.getAnimations()[0],T=()=>{const g=a.effect.getTiming();return [g.duration,g.delay,g.iterations,g.direction,g.fill,a.playState].join()};out.push('timing '+T());
d.style.animationPlayState='paused';out.push('paused '+T()+' '+(a.startTime===null));d.style.animationPlayState='';out.push('runs '+T());
d.style.animationDuration='4s';d.style.animationDelay='1s';d.style.animationDirection='reverse';d.style.animationFillMode='both';d.style.animationIterationCount='3';out.push('changed '+a.playState+' '+T()+' '+(d.getAnimations()[0]===a));
a.pause();d.style.animationPlayState='running';out.push('held by script '+T());d.style.animationPlayState='paused';d.style.animationPlayState='';out.push('still '+T());a.play();out.push('played '+T());d.style.animationPlayState='paused';out.push('and paused by the style '+T());
d.remove()}
}
{
const d=document.body.appendChild(document.createElement('div')),c=getComputedStyle(d);
const t=(a,b)=>{d.style.cssText='position:relative;font-size:10px;transition:none;'+a;c.width;d.style.transition='all 9s';d.style.cssText+=b;c.width;out.push(d.getAnimations().map(x=>x.transitionProperty+' '+x.effect.getKeyframes().map(k=>Object.entries(k).filter(([n])=>!/ffset|easing|composite/.test(n)).join()).join(' to ')).sort().join(' | '));};
t('width:1em;max-height:50px;margin:0 2px','width:30%;max-height:5em;margin:4px');
t('border:1px solid red;border-radius:2px/3px;background:red','border-color:blue;border-radius:10%;background:rgba(0,0,0,.5)');
t('box-shadow:0 0 1px red;filter:blur(1px);clip-path:inset(1px)','box-shadow:1px 2px 3px 4px blue;filter:blur(3px);clip-path:inset(3px)');
t('z-index:1;line-height:10px;letter-spacing:1px;text-indent:1px','z-index:4;line-height:20px;letter-spacing:2px;text-indent:1em');
t('left:1px;opacity:.2;transform:rotate(3deg);flex-grow:1;gap:1px','left:20px;opacity:.5;transform:none;flex-grow:2;gap:3px');
d.remove();
}
out.push('end');
