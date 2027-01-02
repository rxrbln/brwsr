// Which properties a transition or an animation moves: lengths in the size of the font, corners each on its own, logical names by the direction
var out = [];
{
const sh=document.createElement('style');document.head.append(sh);const list=d=>d.getAnimations().map(a=>a.transitionProperty).sort().join();
const t=(name,a,b,...p)=>{sh.textContent='.a{'+a+'} .a.b{'+b+'}';const d=document.createElement('div');d.className='a';d.style.transition='all 100s linear';document.body.append(d);const c=getComputedStyle(d);c.width;d.className='a b';c.width;let l=[list(d)];for(const s of [0,50000]){for(const x of d.getAnimations()){x.pause();x.currentTime=s}l.push(p.map(n=>c[n]).join(' '))}out.push(name+': '+l.join(' | '));d.remove()};
t('em alone','font-size:20px;width:1em','font-size:10px','width');
t('em and em','font-size:20px;width:1em;padding-left:2em','font-size:10px;width:10em','width','paddingLeft');
t('em only width listed','font-size:20px;width:1em;height:1em','font-size:10px;width:10em;transition:width 100s linear!important','width','height');
t('translate','font-size:20px;transform:translateX(1em);translate:1em','font-size:10px;transform:translateX(4em)','transform','translate');
t('shadow','font-size:20px;box-shadow:1em 0 red','font-size:10px;box-shadow:4em 0 red','boxShadow');
t('calc','font-size:20px;width:calc(1em + 10%);margin-left:calc(1em + 2px)','font-size:10px;width:calc(1em + 20%)','marginLeft');
t('radius','font-size:20px;border:1em solid red;border-radius:1em;letter-spacing:1em;line-height:2em','font-size:10px','borderTopWidth','borderTopLeftRadius','letterSpacing','lineHeight');
t('number line','font-size:20px;line-height:2','font-size:10px','lineHeight');
t('grid gap','display:grid;font-size:20px;gap:1em;','font-size:10px','rowGap');
t('inset','position:relative;font-size:20px;left:1em','font-size:10px','left');
}
{
const sh=document.createElement('style');document.head.append(sh);const list=d=>d.getAnimations().map(a=>a.transitionProperty).sort().join();
const C=['borderTopLeftRadius','borderTopRightRadius','borderBottomRightRadius','borderBottomLeftRadius'];
const t=(name,a,b,tr)=>{sh.textContent='.a{'+a+'} .a.b{'+b+'}';const d=document.createElement('div');d.className='a';d.style.transition=tr;document.body.append(d);const c=getComputedStyle(d);c.width;d.className='a b';c.width;let l=[list(d)];for(const x of d.getAnimations()){x.pause();x.currentTime=50000}l.push(C.map(n=>c[n]).join(' '));out.push(name+': '+l.join(' | '));d.remove()};
t('one listed','border-radius:0','border-radius:10px','border-top-left-radius 100s linear');
t('shorthand','border-radius:0','border-radius:10px 20px','border-radius 100s linear');
t('two times','border-radius:0','border-radius:10px','border-radius 100s linear, border-bottom-left-radius 200s linear');
t('one changes','border-radius:4px','border-radius:4px 8px 4px 4px','all 100s linear');
t('logical','border-radius:4px','border-radius:8px','border-start-start-radius 100s linear');
t('logical rtl','direction:rtl;border-radius:4px','border-radius:8px','border-start-start-radius 100s linear, border-end-start-radius 100s linear');
t('logical vertical','writing-mode:vertical-rl;border-radius:4px','border-radius:8px','border-start-end-radius 100s linear');
t('ellipse','border-radius:4px/8px','border-radius:10%/50%','all 100s linear');
{sh.textContent='@keyframes k{to{border-top-left-radius:20px}} @keyframes l{to{border-bottom-right-radius:40px}} .a{border-radius:10px;animation:k 100s linear,l 100s linear}';const d=document.createElement('div');d.className='a';document.body.append(d);for(const x of d.getAnimations()){x.pause();x.currentTime=50000}const c=getComputedStyle(d);out.push('two animations: '+C.map(n=>c[n]).join(' '));
d.remove()}
}
{
const sh=document.createElement('style');document.head.append(sh);const list=d=>d.getAnimations().map(a=>a.transitionProperty).sort().join();
const t=(name,a,b,tr,...p)=>{sh.textContent='.a{'+a+'} .a.b{'+b+'}';const d=document.createElement('div');d.className='a';d.style.transition=tr;document.body.append(d);const c=getComputedStyle(d);c.width;d.className='a b';c.width;let l=[list(d)];for(const x of d.getAnimations()){x.pause();x.currentTime=50000}l.push(p.map(n=>c[n]).join(' '));out.push(name+': '+l.join(' | '));d.remove()};
for(const [n,w] of [['ltr',''],['rtl','direction:rtl;'],['vertical','writing-mode:vertical-rl;'],['vertical lr','writing-mode:vertical-lr;direction:rtl;']]){
t(n+' size',w+'width:10px;height:10px','width:20px;height:20px','inline-size 100s linear','width','height');
t(n+' block size',w+'width:10px;height:10px','width:20px;height:20px','block-size 100s linear','width','height');
t(n+' max',w+'max-width:10px;max-height:10px','max-width:20px;max-height:20px','max-inline-size 100s linear','maxWidth','maxHeight');
t(n+' margin start',w+'margin:10px','margin:20px','margin-inline-start 100s linear','margin');
t(n+' padding end',w+'padding:10px','padding:20px','padding-block-end 100s linear','padding');
t(n+' inset',w+'position:absolute;inset:10px','inset:20px','inset-inline-start 100s linear','top','right','bottom','left');
t(n+' border',w+'border:10px solid red','border:20px solid blue','border-inline-end-width 100s linear, border-block-start-color 100s linear','borderWidth','borderColor');
t(n+' border pair',w+'border:10px solid red','border:20px solid red','border-inline 100s linear','borderWidth');
t(n+' set logical',w+'inline-size:10px;block-size:2px;min-block-size:5px','inline-size:20px;min-block-size:15px','all 100s linear','width','height','minWidth','minHeight');
sh.textContent='@keyframes k{from{inline-size:10px;margin-inline-start:4px;border-end-end-radius:2px}to{inline-size:30px;margin-inline-start:8px;border-end-end-radius:4px}} .a{'+w+'width:5px;height:5px;margin:0;animation:k 100s linear}';
{const d=document.createElement('div');d.className='a';document.body.append(d);for(const x of d.getAnimations()){x.pause();x.currentTime=50000}const c=getComputedStyle(d);out.push(n+' keyframes '+[c.width,c.height,c.margin,c.borderRadius].join(' | '));d.remove()}}
}
out.push('end');
