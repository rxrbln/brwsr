// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
// Pictures in a Worker, without elements
var out = [];
const worker = new Worker(URL.createObjectURL(new Blob([`(async () => {
  const out = [], t = async (n, f) => { let r; try { r = await f(); } catch (e) { r = '! ' + e.name; } out.push(n + ' ' + (typeof r === 'object' ? JSON.stringify(r) : r)); };
  const px = (b) => { const x = new OffscreenCanvas(b.width, b.height).getContext('2d'); x.drawImage(b, 0, 0); return b.width + 'x' + b.height + ' ' + [...x.getImageData(0, 0, b.width, b.height).data]; };
  await t('names', () => ['ImageData', 'ImageBitmap', 'OffscreenCanvas', 'OffscreenCanvasRenderingContext2D', 'createImageBitmap', 'Path2D', 'CanvasGradient', 'CanvasPattern', 'HTMLCanvasElement', 'CanvasRenderingContext2D', 'Image'].map((n) => typeof self[n]));
  const d = new ImageData(new Uint8ClampedArray([255, 0, 0, 255, 0, 0, 255, 255]), 1, 2), c = new OffscreenCanvas(1, 2); c.getContext('2d').putImageData(d, 0, 0);
  await t('instanceof', () => [d instanceof ImageData, {} instanceof ImageBitmap, c instanceof OffscreenCanvas]);
  for (const [n, s] of [['data', d], ['canvas', c], ['blob', await c.convertToBlob()], ['bitmap', await createImageBitmap(d)]]) {
    await t(n, async () => px(await createImageBitmap(s))); await t(n + ' flip', async () => px(await createImageBitmap(s, { imageOrientation: 'flipY' })));
  }
  await t('object', () => createImageBitmap({})); await t('bad blob', () => createImageBitmap(new Blob(['x'])));
  const b = await createImageBitmap(d); postMessage([out, b], [b]); await t('sent', () => [b.width, b.height]); postMessage([[out.pop()]]);
})()`])));
const fromPage = (b) => { const c = document.createElement('canvas'), x = c.getContext('2d'); c.width = b.width; c.height = b.height; x.drawImage(b, 0, 0); return b.width + 'x' + b.height + ' ' + [...x.getImageData(0, 0, b.width, b.height).data]; };
worker.onmessage = (e) => { out.push(...e.data[0]); if (e.data[1]) out.push('page ' + (e.data[1] instanceof ImageBitmap) + ' ' + fromPage(e.data[1])); else out.push('end'); };
worker.onerror = (e) => { out.push('broken ' + e.message); };
