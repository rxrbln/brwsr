// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
var out = [];
const t = async (n, f) => { let r; try { r = await f(); } catch (e) { r = '! ' + e.name; } out.push(n + ' ' + (typeof r === 'object' ? JSON.stringify(r) : r)); };
const px = (b, n = 99) => { const k = document.createElement('canvas'), x = k.getContext('2d'); k.width = b.width; k.height = b.height; x.drawImage(b, 0, 0); return b.width + 'x' + b.height + ' ' + [...x.getImageData(0, 0, b.width, b.height).data].slice(0, n * 4).join(); };
(async () => {
  // 3 x 2: red green blue / white black half red
  const d = new ImageData(new Uint8ClampedArray([255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 255, 255, 0, 0, 0, 255, 255, 0, 0, 128]), 3, 2);
  const c = document.createElement('canvas'); c.width = 3; c.height = 2; c.getContext('2d').putImageData(d, 0, 0);
  const blob = await new Promise((r) => c.toBlob(r)), img = new Image; img.src = c.toDataURL(); await img.decode();
  const off = new OffscreenCanvas(3, 2); off.getContext('2d').putImageData(d, 0, 0);
  for (const [n, s] of [['data', d], ['canvas', c], ['blob', blob], ['img', img], ['offscreen', off], ['bitmap', await createImageBitmap(d)]]) {
    await t(n, async () => px(await createImageBitmap(s))); await t(n + ' flip', async () => px(await createImageBitmap(s, { imageOrientation: 'flipY' })));
    await t(n + ' crop', async () => px(await createImageBitmap(s, 1, 0, 1, 2))); await t(n + ' crop flip', async () => px(await createImageBitmap(s, 1, 0, 2, 2, { imageOrientation: 'flipY' })));
    await t(n + ' beyond', async () => px(await createImageBitmap(s, -1, -1, 3, 2))); await t(n + ' negative', async () => px(await createImageBitmap(s, 3, 2, -2, -1)));
    await t(n + ' pixelated', async () => px(await createImageBitmap(s, { resizeWidth: 6, resizeHeight: 2, resizeQuality: 'pixelated' }), 12));
  }
  for (const a of [[{ resizeWidth: 6 }], [{ resizeHeight: 4 }], [{ resizeWidth: 5 }], [{ resizeWidth: 1 }], [{ resizeWidth: 1, resizeHeight: 1 }], [{ resizeWidth: 7, resizeHeight: 1 }], [0, 0, 2, 1, { resizeWidth: 5 }], [0, 0, 3, 1, { resizeHeight: 5 }]]) await t('size ' + JSON.stringify(a), async () => { const b = await createImageBitmap(d, ...a); return [b.width, b.height]; });
  for (const o of [{ resizeWidth: 0 }, { resizeHeight: 0 }, { resizeWidth: -1 }, { resizeWidth: NaN }, { resizeWidth: 2 ** 32 }, { imageOrientation: 'none' }, { imageOrientation: 'from-image' }, { imageOrientation: 'x' }, { premultiplyAlpha: 'x' }, { premultiplyAlpha: 'none' }, { premultiplyAlpha: 'premultiply' }, { resizeQuality: 'x' }, { colorSpaceConversion: 'none' }, { colorSpaceConversion: 'x' }, null, undefined, 5, { imageOrientation: undefined }]) await t('option ' + JSON.stringify(o), async () => px(await createImageBitmap(d, o)));
  await t('none', () => createImageBitmap()); await t('3', () => createImageBitmap(d, 1, 1)); await t('4', () => createImageBitmap(d, 0, 0, 1)); await t('zero', () => createImageBitmap(d, 0, 0, 0, 1)); await t('zero h', () => createImageBitmap(d, 0, 0, 1, 0)); await t('null', () => createImageBitmap(null)); await t('object', () => createImageBitmap({})); await t('fraction', async () => px(await createImageBitmap(d, 0.9, 0.9, 1.9, 1.9)));
  await t('bad blob', () => createImageBitmap(new Blob(['x']))); await t('no image', () => createImageBitmap(new Image)); await t('broken', async () => { const i = new Image; i.src = 'data:image/png,x'; await i.decode().catch(() => 0); return createImageBitmap(i); }); await t('empty canvas', () => { const k = document.createElement('canvas'); k.width = 0; return createImageBitmap(k); }); await t('closed', async () => { const b = await createImageBitmap(d); b.close(); return [b.width, b.height, await createImageBitmap(b).catch((e) => e.name)]; });
  await t('svg', async () => { const i = new Image; i.src = 'data:image/svg+xml,' + encodeURIComponent('<svg xmlns="http://www.w3.org/2000/svg" width="4" height="2"><rect width="4" height="1" fill="red"/></svg>'); await i.decode(); return px(await createImageBitmap(i, { imageOrientation: 'flipY' })); });
  await t('later', async () => { const l = []; const p = createImageBitmap(d).then(() => l.push('bitmap')); await 0; l.push('micro'); await p; return l; }); await t('change', async () => { const e = new ImageData(1, 1), p = createImageBitmap(e); e.data[3] = 255; return px(await p); });
  await t('statics', () => [createImageBitmap.length, createImageBitmap.name, ImageBitmap.length, Object.getOwnPropertyNames(ImageBitmap.prototype).sort()]);
  // The size is a whole number; how pixels are made smaller is not defined
  await t('whole', async () => { const b = await createImageBitmap(d, { resizeWidth: 1.9 }); return b.width + 'x' + b.height; });
  // Smooth scaling
  const g = new ImageData(8, 8); for (let i = 0; i < 64; i++) g.data.set([i * 4, (i % 8) * 36, (i >> 3) * 36, 255], i * 4);
  for (const q of ['low', 'medium', 'high', undefined]) for (const w of q === 'high' ? [4, 2, 3] : [4, 2, 3, 12]) await t('smooth ' + q + ' ' + w, async () => px(await createImageBitmap(g, { resizeWidth: w, resizeQuality: q }), 4));
  const gl = document.createElement('canvas').getContext('webgl');
  if (gl) {
    const up = async (o, flip, pre, src = d) => { const b = o === 'direct' ? src : await createImageBitmap(src, o), T = gl.createTexture(), F = gl.createFramebuffer(), v = new Uint8Array(24); gl.pixelStorei(gl.UNPACK_FLIP_Y_WEBGL, flip); gl.pixelStorei(gl.UNPACK_PREMULTIPLY_ALPHA_WEBGL, pre); gl.bindTexture(gl.TEXTURE_2D, T); gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, gl.RGBA, gl.UNSIGNED_BYTE, b); gl.bindFramebuffer(gl.FRAMEBUFFER, F); gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, T, 0); gl.readPixels(0, 0, 3, 2, gl.RGBA, gl.UNSIGNED_BYTE, v); return [...v].join() + ' ' + gl.getError(); };
    for (const o of ['direct', undefined, { premultiplyAlpha: 'none' }, { premultiplyAlpha: 'premultiply' }, { imageOrientation: 'flipY', premultiplyAlpha: 'none' }]) for (const flip of [0, 1]) for (const pre of [0, 1]) await t('gl ' + JSON.stringify(o) + ' ' + flip + pre, () => up(o, flip, pre));
    await t('gl canvas', () => up('direct', 0, 0, c)); await t('gl canvas bitmap', () => up(undefined, 0, 0, c)); await t('gl blob none', () => up({ premultiplyAlpha: 'none' }, 0, 0, blob)); await t('gl blob', () => up(undefined, 0, 0, blob));
  } else out.push('no webgl');
  out.push('end');
})().catch((e) => out.push('broken ' + e + e.stack));
