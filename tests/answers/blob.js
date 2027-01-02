// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
var out = [];
async function run() {
  const t = async (n, f) => { let r; try { r = await f(); } catch (e) { r = '! ' + e.name; } out.push(n + ' ' + (typeof r === 'object' ? JSON.stringify(r) : r)); };
  const txt = async (b) => b.size + ':' + b.type + ':' + await b.text();
  await t('empty', () => txt(new Blob())); await t('undefined', () => txt(new Blob(undefined))); await t('null', () => txt(new Blob(null))); await t('text', () => txt(new Blob('abc'))); await t('number', () => txt(new Blob(1))); await t('object', () => txt(new Blob({})));
  await t('set', () => txt(new Blob(new Set(['a', 'b'])))); await t('typed', () => txt(new Blob(new Uint8Array([1, 20, 3])))); await t('generator', () => txt(new Blob((function* () { yield 'x'; yield 2; })()))); await t('String', () => txt(new Blob(new String('ab'))));
  await t('parts', () => txt(new Blob(['a', 1, null, undefined, { toString: () => 'o' }, [1, 2], new Blob(['in']), new Uint8Array([65]), new Uint16Array([0x4242]), new DataView(new Uint8Array([67, 68, 69]).buffer, 1, 1), new ArrayBuffer(0), '\ud800', 'é'])));
  await t('symbol', () => new Blob([Symbol()])); await t('function', () => txt(new Blob([() => 1])));
  for (const type of ['TEXT/Plain;Charset=X', 'a\nb', 'é', undefined, null, 5, 'x y']) await t('type ' + type, () => new Blob([], { type }).type);
  await t('options null', () => txt(new Blob(['a'], null))); await t('options 1', () => new Blob(['a'], 1)); await t('options fn', () => txt(new Blob(['a'], () => 1))); await t('endings', async () => [...new Uint8Array(await new Blob(['a\r\nb\rc\nd\n\r'], { endings: 'native' }).arrayBuffer())]); await t('endings bad', () => new Blob([], { endings: 'x' })); await t('endings null', () => new Blob([], { endings: null }));
  await t('order', () => { const l = []; new Blob({ [Symbol.iterator]: () => { l.push('parts'); return [][Symbol.iterator](); } }, { get type() { l.push('type'); return ''; }, get endings() { l.push('endings'); } }); return l; });
  const b = new Blob(['0123456789'], { type: 'a/b' });
  for (const a of [[], [2], [2, 5], [-3], [-3, -1], [5, 2], [0, 100], [-100, 3], [NaN], ['3', '4'], [1.9, 4.9], [undefined, 3], [null, 3], [3, undefined], [3, null], [0, 2, 'X/Y'], [0, 2, 'é'], [0, 2, null], [1e20], [-1e20, 1], [Infinity]]) await t('slice ' + a.map(String), () => txt(b.slice(...a)));
  await t('slice of slice', () => txt(b.slice(2, 8).slice(1, 3))); await t('no new', () => Blob()); await t('tag', () => [Object.prototype.toString.call(b), Object.prototype.toString.call(new File([], '')), Blob.length, File.length, b.slice.length, Object.keys(b).length, Object.getOwnPropertyNames(Blob.prototype).sort()]);
  await t('buffer copy', async () => { const a = await b.arrayBuffer(); new Uint8Array(a)[0] = 65; const c = new Uint8Array([66]), d = new Blob([c]); c[0] = 67; return [await b.text(), await d.text(), a.byteLength]; });
  await t('bytes', async () => b.bytes ? [(await b.slice(3, 5).bytes()).buffer.byteLength, await b.slice(3, 5).bytes()] : 0); await t('stream', async () => { const r = b.slice(2, 4).stream().getReader(), c = await r.read(); c.value[0] = 65; return [[...c.value], (await r.read()).done, await b.text()]; });
  await t('file 0', () => new File()); await t('file 1', () => new File([])); await t('file', () => { const f = new File(['ab'], 'n\ud800/x', { type: 'A/B', lastModified: 12.7 }); return [f.name.length, f.type, f.lastModified, f.size, f.webkitRelativePath, f instanceof Blob, f.slice(0, 1) instanceof File]; });
  await t('file undefined', () => [new File([], undefined).name, new File([], null).name, Math.abs(new File([], 'x').lastModified - Date.now()) < 1000, new File([], 'x', { lastModified: undefined }).lastModified > 9, new File([], 'x', { lastModified: null }).lastModified, new File([], 'x', { lastModified: new Date(5) }).lastModified, new File([], 'x', { lastModified: NaN }).lastModified]);
  await t('file names', () => Object.getOwnPropertyNames(File.prototype).sort());
  await t('clone', async () => { const f = structuredClone({ f: new File(['ab'], 'n', { type: 'a/b', lastModified: 3 }), s: b.slice(2, 4) }); return [f.f instanceof File, f.f.name, f.f.lastModified, f.f.type, await f.f.text(), await txt(f.s)]; });
  // Addresses
  await t('url', () => { const u = URL.createObjectURL(b); return u.replace(/[0-9a-f]{8}-[0-9a-f]{4}-4[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}$/, 'UUID').replace(/^blob:.*\//, 'blob:ORIGIN/'); }); await t('url bad', () => URL.createObjectURL({})); await t('url text', () => URL.createObjectURL('a')); await t('url none', () => URL.createObjectURL()); await t('revoke none', () => URL.revokeObjectURL()); await t('revoke x', () => String(URL.revokeObjectURL('x')));
  await t('url fetch', async () => { const u = URL.createObjectURL(b.slice(1, 3, 'text/x')), r = await fetch(u), v = [await r.text(), r.headers.get('content-type'), r.headers.get('content-length'), r.status]; URL.revokeObjectURL(u); let e = ''; try { await fetch(u); } catch (x) { e = x.name; } return [...v, e]; });
  await t('url statics', () => [URL.name, URL.length, ...['canParse', 'parse', 'createObjectURL', 'revokeObjectURL'].map((k) => [URL[k].name, URL[k].length, Object.getOwnPropertyDescriptor(URL, k).enumerable].join())]);
  await t('url forms', () => ['a://', 'a://b', 'x://h/p?q#h', 'foo:///p', 'data:,x y'].map((u) => { const x = new URL(u); return [x.href, x.host, x.pathname, x.origin].join(' '); }));
  // Pair iterators
  const H = () => new Headers([['b', '2'], ['a', '1'], ['c', '3']]), F = () => { const f = new FormData; f.append('a', '1'); f.append('b', '2'); f.append('c', '3'); return f; };
  for (const [n, M] of [['headers', H], ['form', F], ['params', () => new URLSearchParams('a=1&b=2&c=3')]]) {
    await t(n + ' forEach', () => { const o = M(), r = []; o.forEach((v, k, me) => { o.delete('b'); r.push(k + v + (me === o)); }); return r; });
    await t(n + ' iterate', () => { const o = M(), r = []; for (const [k, v] of o) { r.push(k + v); o.delete(k); } return r; });
    await t(n + ' keys', () => { const o = M(), r = []; for (const k of o.keys()) { r.push(k); if (r.length < 6) o.append('z' + r.length, 'x'); } return r; });
    await t(n + ' after', () => { const o = M(), i = o.values(); while (!i.next().done); o.append('zz', 'n'); return [i.next().value, i.next().done]; });
    await t(n + ' kinds', () => { const o = M(), i = o.entries(), p = Object.getPrototypeOf(i); return [Object.prototype.toString.call(i), i[Symbol.iterator]() === i, Object.getOwnPropertyNames(p), Object.getPrototypeOf(p) === Object.getPrototypeOf(Object.getPrototypeOf([][Symbol.iterator]())), o[Symbol.iterator] === o.entries, o.entries.name, o.forEach.length, [...o].length]; });
    await t(n + ' wrong', () => { const i = M().entries(); return i.next.call({}); }); await t(n + ' forEach 0', () => M().forEach()); await t(n + ' forEach x', () => M().forEach({}));
  }
  out.push('end');
}
run().catch((e) => out.push('broken ' + e));
