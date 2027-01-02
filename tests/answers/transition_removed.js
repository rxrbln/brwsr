// What leaves the document ends its transitions and animations, also when it is put in again at once; playState is that of the present styles
var out = [];
{
const sh=document.createElement('style');document.head.append(sh);const list=d=>d.getAnimations().map(a=>a.transitionProperty).join();
const mk=(css)=>{sh.textContent=css;const d=document.createElement('div');d.className='a';document.body.append(d);return d};
let d=mk('.a{opacity:1;transition:opacity 100s linear;@starting-style{opacity:0}}');const other=document.body.appendChild(document.createElement('p'));
out.push('0 '+list(d));for(const a of d.getAnimations()){a.pause();a.currentTime=50000}
d.remove();document.body.append(d);out.push('moved '+getComputedStyle(d).opacity+' '+list(d));
for(const a of d.getAnimations()){a.pause();a.currentTime=50000}
other.append(d);out.push('moved again '+getComputedStyle(d).opacity+' '+list(d));
d.remove();out.push('removed '+list(d)+' '+document.getAnimations().length);
document.body.append(d);out.push('in '+getComputedStyle(d).opacity);d.remove();
// without starting style
d=mk('.a{opacity:1;transition:opacity 100s linear} .a.b{opacity:0}');getComputedStyle(d).opacity;d.className='a b';out.push('plain '+list(d));for(const a of d.getAnimations()){a.pause();a.currentTime=50000}
d.remove();document.body.append(d);out.push('plain moved '+getComputedStyle(d).opacity+' '+list(d));
d.className='a';d.remove();document.body.append(d);out.push('plain moved and changed '+getComputedStyle(d).opacity+' '+list(d));d.remove();
d=mk('@keyframes k{from{opacity:0}to{opacity:0.5}} .a{animation:k 100s linear}');const a0=d.getAnimations()[0];a0.pause();a0.currentTime=50000;out.push('anim '+getComputedStyle(d).opacity);
d.remove();document.body.append(d);out.push('anim moved '+(d.getAnimations()[0]===a0)+' '+getComputedStyle(d).opacity+' '+a0.playState);d.remove();out.push('anim removed '+d.getAnimations().length+' '+a0.playState);
// em
d=mk('.a{font-size:20px;width:1em;transition:width 100s linear} .a.b{font-size:10px;width:10em}');getComputedStyle(d).width;d.className='a b';for(const a of d.getAnimations()){a.pause();a.currentTime=0}out.push('em '+getComputedStyle(d).width);for(const a of d.getAnimations())a.currentTime=50000;out.push('em '+getComputedStyle(d).width);
d.remove();
}
{
const sh=document.createElement('style');document.head.append(sh);
{sh.textContent='@keyframes k{to{color:red}}';const d=document.body.appendChild(document.createElement('div'));d.style.cssText='animation:k 100s;opacity:1;transition:opacity 100s';getComputedStyle(d).opacity;d.style.opacity=0;const a=d.getAnimations();out.push('states '+a.map(x=>x.playState).join());d.style.animation='none';out.push('none '+a.map(x=>x.playState).join());d.style.transition='none';out.push('no transition '+a.map(x=>x.playState+' '+x.currentTime).join());d.style.cssText='animation:k 100s';const b=d.getAnimations()[0];d.style.animationPlayState='paused';out.push('paused '+b.playState);d.style.display='none';out.push('hidden '+b.playState);d.remove()}
}
{
const sh=document.createElement('style');document.head.append(sh);
{sh.textContent='';const d=document.body.appendChild(document.createElement('div'));const ev=[];for(const t of ['transitionrun','transitioncancel','animationstart','animationcancel'])d.addEventListener(t,e=>ev.push(e.type+' '+(e.propertyName||e.animationName)));
d.style.cssText='opacity:1;transition:opacity 100s';getComputedStyle(d).opacity;d.style.opacity=0;getComputedStyle(d).opacity;sh.textContent='@keyframes k{to{color:red}}';d.style.animation='k 100s';getComputedStyle(d).color;
requestAnimationFrame(()=>requestAnimationFrame(()=>{const a=d.getAnimations();d.remove();out.push('at once '+a.map(x=>x.playState).join());const wait=(n,f)=>n?requestAnimationFrame(()=>{getComputedStyle(d).color;wait(n-1,f)}):f();wait(4,()=>{out.push('events of a removed one: '+ev.sort().join());ev.length=0;document.body.append(d);wait(4,()=>{out.push('back: '+ev.join()+' '+d.getAnimations().length);out.push('end')})})}))}
}
