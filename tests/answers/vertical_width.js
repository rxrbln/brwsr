// CSS Writing Modes 4, 7.3: an automatic width of a block with vertical lines is that of its lines
var out = [];
const m=(n,css,inner='')=>{const d=document.body.appendChild(document.createElement('div'));d.style.cssText=css;d.innerHTML=inner;out.push(n+' '+getComputedStyle(d).width+' '+getComputedStyle(d).height);d.remove()};
const v='writing-mode:vertical-rl;';
m('auto',v);m('height',v+'height:10px');m('min-width',v+'height:10px;min-width:10px');m('inline-size',v+'inline-size:10px;min-block-size:5px');m('inner',v+'height:30px','<p style="margin:0;width:20px"></p>');m('inner and min',v+'height:30px;min-width:50px','<p style="margin:0;width:20px"></p>');m('max',v+'height:30px;max-width:10px','<p style="margin:0;width:20px"></p>');m('float',v+'float:left;height:30px;min-width:9px');
m('border box',v+'box-sizing:border-box;padding:2px;min-width:30px;height:30px','<p style="margin:0;width:20px"></p>');m('padding',v+'padding:2px;height:30px','<p style="margin:0;width:20px"></p><p style="margin:0;width:5px"></p>');m('left to right','writing-mode:vertical-lr;height:30px','<p style="margin:0;width:20px"></p>');
for(const mode of ['vertical-rl','vertical-lr'])for(const more of ['','min-width:50px;','max-width:10px;']){const d=document.body.appendChild(document.createElement('div'));d.style.cssText='height:30px;writing-mode:'+mode+';'+more;d.innerHTML='<p style="margin:0;width:20px"></p><p style="margin:0;width:5px"></p>';const x=d.getBoundingClientRect().left;out.push(mode+' '+more+[...d.children].map(e=>e.getBoundingClientRect().left-x).join());d.remove()}
out.push('end');
