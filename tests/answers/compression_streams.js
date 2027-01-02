// CompressionStream and DecompressionStream: formats, damaged data, what they take, and when output comes
var out = [];
const say = (n, f) => { let r; try { r = f(); } catch (e) { r = 'throws ' + e.constructor.name + ': ' + e.message; } out.push(n + ': ' + r); };
const bytes = (...a) => new Uint8Array(a), text = s => new TextEncoder().encode(s), hex = u => Array.from(u, b => b.toString(16).padStart(2, '0')).join('');
const join = a => { const n = a.reduce((s, c) => s + c.length, 0), r = new Uint8Array(n); let at = 0; for (const c of a) { r.set(c, at); at += c.length; } return r; };
const err = e => e instanceof Error || e instanceof DOMException ? e.constructor.name + ': ' + e.message.replace(/^Failed to execute '.*?': /, '').replace(/not valid: .*/, 'not valid.') : 'value ' + e; // without the words of zlib
// Writes the parts one after the other, then closes; what comes out, or how it ends
async function through(stream, parts, close = true) {
  const w = stream.writable.getWriter(), r = stream.readable.getReader(), got = []; let bad = '', write = '';
  const reads = (async () => { try { for (;;) { const { done, value } = await r.read(); if (done) return 'done'; got.push(value); } } catch (e) { return err(e); } })();
  for (const p of parts) await w.write(p).catch(e => { write = ' write ' + err(e); });
  if (close) await w.close().catch(e => { bad = ' close ' + err(e); });
  return { data: join(got), end: await reads + bad + write, kinds: [...new Set(got.map(c => c.constructor.name))].join() };
}
async function run() {
  for (const C of [CompressionStream, DecompressionStream]) {
    const n = C.name;
    say(n + ' members', () => Object.getOwnPropertyNames(C.prototype).sort().join() + ' ' + C.length + ' ' + Object.prototype.toString.call(new C('gzip')));
    for (const f of ['gzip', 'deflate', 'deflate-raw', 'brotli', 'zstd', 'GZIP', 'br', '', null, { toString() { return 'gzip'; } }]) say(n + ' ' + String(f), () => (new C(f), 'ok'));
    say(n + ' none', () => new C());
    say(n + ' same', () => { const s = new C('gzip'); return [s.readable === s.readable, s.readable.constructor.name, s.writable.constructor.name, s.readable.locked]; });
  }
  const long = text('The quick brown fox jumps over the lazy dog. '.repeat(3000)), noise = new Uint8Array(70000); let x = 1; for (let i = 0; i < noise.length; i++) { x = (x * 1103515245 + 12345) >>> 0; noise[i] = x >>> 16; }
  const packed = {};
  for (const f of ['gzip', 'deflate', 'deflate-raw']) {
    for (const [name, parts] of Object.entries({ empty: [], nothing: [bytes()], one: [bytes(65)], parts: [text('ab'), text('cabcabcabc'), text('d')], long: [long], noise: [noise], mixed: [long, noise, long] })) {
      const c = await through(new CompressionStream(f), parts), d = await through(new DecompressionStream(f), [c.data]), want = join(parts);
      out.push(f + ' ' + name + ': ' + c.end + ' ' + c.kinds + ', back ' + d.end + ' ' + d.kinds + ' ' + (hex(d.data) === hex(want)) + (c.data.length < want.length / 20 ? ' small' : c.data.length > want.length + 100 ? ' large' : ''));
      packed[name] = c.data;
    }
    out.push(f + ' starts ' + hex(packed.long.slice(0, f === 'gzip' ? 10 : f === 'deflate' ? 2 : 0)));
    const p = packed.parts, cases = { cut: [p.slice(0, -1)], 'cut early': [p.slice(0, 3)], none: [], 'junk after': [join([p, bytes(1)])], 'junk in a part of its own': [p, bytes(1, 2)], 'empty part after': [p, bytes()], twice: [join([p, p])], 'bytes alone': Array.from(p, b => bytes(b)),
      'wrong start': [bytes(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13)], 'wrong sum': [join([p.slice(0, -5), p.slice(-5).map(b => b ^ 1)])], 'bad block': [join([bytes(...({ gzip: [31, 139, 8, 0, 0, 0, 0, 0, 0, 3], deflate: [120, 156] }[f] || [])), bytes(7, 255, 255)])] };
    if (f === 'deflate-raw') delete cases['wrong sum'];
    for (const n in cases) { const d = await through(new DecompressionStream(f), cases[n]); out.push(f + ' ' + n + ': ' + d.end + ' ' + JSON.stringify(new TextDecoder().decode(d.data.slice(0, 20)))); }
    { const s = new DecompressionStream(f), w = s.writable.getWriter(), r = s.readable.getReader(); w.write(packed.long.slice(0, -12)).catch(() => {}); const first = await r.read(); out.push(f + ' before the end: ' + (first.value.length > 0) + ' ' + new TextDecoder().decode(first.value.slice(0, 9))); }
    for (const [n, v] of Object.entries({ string: 'abc', number: 1, null: null, undefined: undefined, object: {}, blob: new Blob(['a']), list: [1, 2] })) {
      const c = await through(new CompressionStream(f), [v], false); out.push(f + ' takes ' + n + ': ' + c.end);
    }
    { const b = packed.parts, d = await through(new DecompressionStream(f), [new DataView(b.buffer, b.byteOffset, 4), b.slice(4).buffer]); out.push(f + ' views: ' + d.end + ' ' + new TextDecoder().decode(d.data)); }
  }
  { const s = new CompressionStream('gzip'), w = s.writable.getWriter(); out.push('wants ' + w.desiredSize); w.write(bytes(1)); out.push('after a write ' + w.desiredSize); const r = s.readable.getReader(); const reason = new RangeError('stop'); w.abort(reason); out.push('abort ' + await r.read().catch(err)); }
  { const s = new DecompressionStream('gzip'), w = s.writable.getWriter(), r = s.readable.getReader(); await r.cancel('no more'); out.push('cancel ' + await w.write(bytes(1)).catch(err)); }
  const res = new Response(new Blob([long]).stream().pipeThrough(new CompressionStream('deflate')).pipeThrough(new DecompressionStream('deflate'))); out.push('pipe ' + ((await res.text()).length === long.length));
}
run().then(() => out.push('end'), e => out.push('broken ' + e.stack)); 0;
