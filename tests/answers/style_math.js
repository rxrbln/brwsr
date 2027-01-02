// Math functions in declared values, as simple as they get without an element (CSS Values 4, 10.12 and 10.13).
// Chromium departs in the order of svh and vh, and in products of lengths with their like below the line
var out = [];
{
const e = document.createElement('div');
const t=(p,...v)=>{for(const x of v){e.style.cssText='';e.style.setProperty(p,x);out.push(p+': '+x+' -> '+e.style.getPropertyValue(p));}};
t('width','calc(1px + 2px)','calc(3px)','calc(1in + 1px)','calc(1px + 1em)','calc(1em + 1px)','calc(10% + 1px + 2em + 5%)','calc(1px - 2em)','calc(2em - 1px)','calc(-1 * 2em + 3px)','calc(2 * (1px + 2em))','calc((1px + 2em) / 2)','calc(1px * 3)','calc(100% / 3)','calc(100% - 20px)','calc(100% - (20px + 1em))','calc(100% - 2 * 20px)','calc(50% + -3px)','min(1px, 2px)','min(10%, 5px)','max(1px + 2px, 1em)','min(calc(1px + 2px), 3em)','clamp(1px, 2em, 3px)','clamp(1px,5px,3px)','calc(min(1px, 2em))','calc(1px + min(1em, 2px))','calc(-5px)','calc(0px)','calc(1px)','CALC(1PX + 1EM)','calc(var(--a) + 1px)','calc(1em * 2 / 3)','calc(1px + 1rem + 1vw + 1ch)','calc(1rem + 1em + 1px + 1%)','round(5px, 2px)','round(up, 5em, 2px)','mod(5px, 3px)','rem(1em, 3px)','abs(-3px)','abs(-1em)','calc(sign(-1px) * 2px)','calc(sign(1em) * 2px)','hypot(3px, 4px)','calc(infinity * 1px)','calc(-infinity * 1px)','calc(NaN * 1px)','calc(pi * 1px)','calc(1px * (2 + 3))','calc(1px*2)','calc((1px))','calc(calc(1px + 1em))','calc(1px + (2px + 1em))','calc(0.1px + 0.2px)','calc(1px / 3)','calc(1e10px)','calc(1q + 1mm + 1cm + 1pt + 1pc)','calc(0% + 1px)','calc(0px + 10%)','calc(0em + 10%)','calc(10% * 0)','calc((100% - 10px) / 3)','calc((100% - 10px) * 2 / 3)','calc(100% * 2 - 10px)','calc(1px - (2em - 3%))','calc(-1 * (2em - 3%))','calc(-1 * min(1em, 3%))','calc(1px - min(1em, 3%))','calc(2 * min(1em, 3%) * 3)','calc(min(1em, 3%) / 2)','calc(1px + 1px * sign(1em))','sin(1)','calc(1px * sin(0deg))','calc(1px * sqrt(4))','calc(1px * pow(2, 3))','calc(1px * log(1))','calc(1em / 1px * 1px)','calc(1px * (1in / 1px))','calc(-1px * 3)','calc(5px + 1cqw)','calc(1svh + 1vh)');
t('z-index','calc(1 + 2)','calc(1.5)','calc(2 * 3)','calc(1.4 + 1)','max(1, 3)','calc(-0.5)','calc(infinity)');
t('opacity','calc(0.5 + 0.1)','calc(50% + 10%)','calc(2)','calc(-1)','calc(1 / 3)');
t('rotate','calc(1turn / 4)','calc(10deg + 1rad)','calc(45deg)','atan2(1px, 1px)','asin(1)','calc(0.5turn + 90deg)');
t('transform','translateX(calc(1px + 2px))','translate(calc(50% - 10px), calc(1em + 1px))','rotate(calc(1turn / 4))','scale(calc(1 + 1))','matrix(calc(1), 0, 0, 1, 0, 0)');
t('transition-duration','calc(1s + 200ms)','calc(1s * 2)','calc(100ms)'); t('animation-delay','calc(-1 * 1s)');
t('color','rgb(calc(100 + 55), 0, 0)','rgb(calc(50%) 0 0)','hsl(calc(180deg / 2) 50% 50%)','color(srgb calc(0.5 + 0.1) 0 0)','rgb(from red calc(r / 2) g b)');
t('margin','calc(1px + 2px) 3px','calc(1px + 1em)'); t('font-size','calc(1em + 2px)','calc(10px + 1vw)','calc(100% + 1px)'); t('line-height','calc(1 + 0.5)','calc(1em + 1px)','calc(100% + 1px)');
t('padding','calc(-5px)','calc(1px - 3px)'); t('border-width','calc(1px + 1px)'); t('flex','calc(1 + 1) 1 calc(10% + 1px)','calc(2) calc(1) 0px'); t('grid-template-columns','calc(1px + 2px) 1fr','repeat(calc(1 + 1), 1fr)','minmax(calc(1px + 1px), 1fr)');
t('background-position','calc(1px + 2px) calc(50% - 1px)'); t('background-image','linear-gradient(calc(45deg + 45deg), red calc(10% + 5%), blue)'); t('filter','blur(calc(1px + 1px))','brightness(calc(1 + 1))'); t('clip-path','inset(calc(1px + 1px) 2px)'); t('box-shadow','calc(1px + 1px) 0 red');
t('aspect-ratio','calc(1 + 1) / 3'); t('tab-size','calc(1 + 1)'); t('font-weight','calc(100 * 4)'); t('columns','calc(1 + 1)'); t('order','calc(1 - 3)'); t('--x','calc(1px + 2px)'); t('width','calc(1px+2px)','calc(1px + 2)','calc(1px * 1px)','calc(1px / 0)','calc(1 / 0 * 1px)','calc()');
t('height','calc(100vh - 60px)','calc(100vh - (1rem * 2))','calc(100vh - 2*(1rem + 4px))','calc(100dvh - env(safe-area-inset-top))','calc(-1 * var(--x))','calc(1px + progress(1, 0, 2) * 1px)','calc(anchor-size(width) + 1px)','calc((1vh + 1px) * 100)');
out.push('end');
}
out.push('end');
