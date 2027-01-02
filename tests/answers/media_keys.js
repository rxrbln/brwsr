// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
var out = [];
async function run() {
  const t = async (n, f) => { let r; try { r = await f(); } catch (e) { r = '! ' + e.name; } out.push(n + ' ' + (typeof r === 'object' ? JSON.stringify(r) : r)); };
  for (const n of ['MediaKeySystemAccess', 'MediaKeys', 'MediaKeySession', 'MediaKeyStatusMap', 'MediaKeyMessageEvent', 'MediaEncryptedEvent']) {
    await t(n, () => { const C = window[n], d = Object.getOwnPropertyDescriptors(C.prototype); return [C.name, C.length, Object.getPrototypeOf(C).name, ...Reflect.ownKeys(d).map((k) => k.toString() + ':' + (d[k].get ? 'g' + (d[k].set ? 's' : '') : typeof d[k].value === 'function' ? d[k].value.length : d[k].value) + (d[k].enumerable ? 'e' : '')).sort()].join(' '); });
    await t(n + ' new', () => String(new window[n]())); await t(n + ' type', () => String(new window[n]('x')));
  }
  await t('encrypted', () => { const e = new MediaEncryptedEvent('a', { initDataType: 'cenc', initData: new ArrayBuffer(3), bubbles: true }), f = new MediaEncryptedEvent('a'); return [e.initDataType, e.initData.byteLength, e.bubbles, e.isTrusted, f.initDataType, f.initData]; });
  await t('encrypted bad', () => new MediaEncryptedEvent('a', { initData: 1 })); await t('encrypted view', () => new MediaEncryptedEvent('a', { initData: new Uint8Array(1) })); await t('encrypted null', () => String(new MediaEncryptedEvent('a', { initData: null }).initData));
  await t('message', () => { const e = new MediaKeyMessageEvent('m', { messageType: 'license-request', message: new ArrayBuffer(2) }); return [e.messageType, e.message.byteLength]; }); await t('message none', () => new MediaKeyMessageEvent('m', {})); await t('message no type', () => new MediaKeyMessageEvent('m', { message: new ArrayBuffer(1) })); await t('message bad', () => new MediaKeyMessageEvent('m', { messageType: 'x', message: new ArrayBuffer(1) })); await t('message no message', () => new MediaKeyMessageEvent('m', { messageType: 'license-request' }));
  const v = document.createElement('video'), P = HTMLMediaElement.prototype;
  await t('element', () => [v.mediaKeys, v.onencrypted, v.onwaitingforkey, 'mediaKeys' in P, 'onencrypted' in P, 'onencrypted' in HTMLElement.prototype, 'onencrypted' in window, v.setMediaKeys.length]);
  await t('set null', async () => String(await v.setMediaKeys(null))); await t('set', () => v.setMediaKeys({})); await t('set none', () => v.setMediaKeys()); await t('set undefined', async () => String(await v.setMediaKeys(undefined)));
  await t('handler', () => { let n = 0; v.onencrypted = () => n++; v.dispatchEvent(new MediaEncryptedEvent('encrypted')); v.onencrypted = 1; return [n, v.onencrypted]; });
  await t('widevine', () => navigator.requestMediaKeySystemAccess('com.widevine.alpha.none', [{}]));
  out.push('end');
}
run().catch((e) => out.push('broken ' + e));
