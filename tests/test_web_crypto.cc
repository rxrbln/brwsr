// crypto and crypto.subtle: every algorithm, format and error, with the answers of Chromium. Where it departs from
// the standard the answers are those of the standard: AES keys of 192 bits, `additionalData: undefined`, algorithm and
// usages that stay the same objects, OperationError for what AES-KW cannot wrap
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"
#include "js/js_engine.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <string>
#include <string_view>

void record_test_result(bool condition, const char* file, int line, const char* expr);

#define CHECK(cond) record_test_result((cond), __FILE__, __LINE__, #cond)

namespace {

constexpr const char* kCases = R"JS(
const S = crypto.subtle, out = [], hex = (b) => [...new Uint8Array(b.buffer || b)].map((x) => x.toString(16).padStart(2, '0')).join('');
const B = (s) => Uint8Array.from(s.match(/../g) || [], (x) => parseInt(x, 16)), T = (s) => new TextEncoder().encode(s), seq = (n, a = 0) => Uint8Array.from({ length: n }, (_, i) => i + a);
const show = (v) => v instanceof ArrayBuffer ? hex(v) : v instanceof CryptoKey ? [v.type, v.extractable, JSON.stringify(v.algorithm), v.usages].join('/') : v && v.publicKey ? 'pair' : JSON.stringify(v);
const t = async (name, f) => { try { out.push(name + ' = ' + show(await f())); } catch (e) { out.push(name + ' ! ' + e.name + (e.name === 'TypeError' ? '' : ': ' + e.message)); } };
const all = ['encrypt', 'decrypt', 'wrapKey', 'unwrapKey'], raw = (k, a, u, x = true) => S.importKey('raw', k, a, x, u);
const k16 = seq(16), k32 = seq(32), iv = seq(16, 100), G = (o = {}) => ({ name: 'AES-GCM', iv: seq(12), ...o });
async function run() {
  for (const h of ['SHA-1', 'sha-256', 'SHA-384', { name: 'SHA-512' }, 'MD5', '', 'SHA256']) await t('digest ' + JSON.stringify(h), () => S.digest(h, T('abc')));
  await t('digest view', () => S.digest('SHA-1', new DataView(T('xabcx').buffer, 1, 3)));
  await t('digest no data', () => S.digest('SHA-1')); await t('digest text', () => S.digest('SHA-1', 'abc')); await t('digest array', () => S.digest('SHA-1', [1]));
  await t('digest {}', () => S.digest({}, T('abc')));
  // Import
  for (const n of ['AES-CBC', 'aes-ctr', 'AES-GCM', { name: 'AES-GCM', length: 128 }]) for (const l of [16, 32]) await t('import ' + JSON.stringify(n) + ' ' + l, () => raw(seq(l), n, ['decrypt', 'encrypt', 'encrypt']));
  await t('import KW', () => raw(k16, 'AES-KW', ['unwrapKey', 'wrapKey'])); await t('import KW encrypt', () => raw(k16, 'AES-KW', ['encrypt']));
  await t('import 15', () => raw(seq(15), 'AES-CBC', all)); await t('import 24', () => raw(seq(24), 'AES-CBC', all)); await t('import 0', () => raw(seq(0), 'AES-CBC', all));
  await t('import u32', () => raw(new Uint32Array([1, 2, 3, 0xffffffff]), 'AES-CBC', all).then((k) => S.exportKey('raw', k)));
  await t('import no usages', () => raw(k16, 'AES-CBC', [])); await t('import sign', () => raw(k16, 'AES-CBC', ['sign'])); await t('import bad usage', () => raw(k16, 'AES-CBC', ['x']));
  await t('import bad format', () => S.importKey('x', k16, 'AES-CBC', true, all)); await t('import spki', () => S.importKey('spki', k16, 'AES-CBC', true, all)); await t('import raw text', () => raw('abc', 'AES-CBC', all));
  await t('import raw jwk', () => raw({ kty: 'oct' }, 'AES-CBC', all)); await t('import jwk bytes', () => S.importKey('jwk', k16, 'AES-CBC', true, all)); await t('import unknown', () => raw(k16, 'AES-XYZ', all));
  await t('import no name', () => raw(k16, {}, all)); await t('import 4 arguments', () => S.importKey('raw', k16, 'AES-CBC', true)); await t('import null', () => raw(k16, null, all));
  await t('digest as key', () => raw(k16, 'SHA-1', all));
  await t('import HMAC', () => raw(k16, { name: 'hmac', hash: 'sha-256' }, ['verify', 'sign'])); await t('import HMAC no hash', () => raw(k16, 'HMAC', ['sign'])); await t('import HMAC MD5', () => raw(k16, { name: 'HMAC', hash: 'MD5' }, ['sign']));
  await t('import HMAC empty', () => raw(seq(0), { name: 'HMAC', hash: 'SHA-1' }, ['sign']));
  for (const length of [0, 1, 120, 121, 127, 128, 129]) await t('import HMAC ' + length, () => raw(new Uint8Array(16).fill(255), { name: 'HMAC', hash: 'SHA-1', length }, ['sign']).then(async (k) => show(k) + ' ' + hex(await S.exportKey('raw', k))));
  await t('import HMAC encrypt', () => raw(k16, { name: 'HMAC', hash: 'SHA-1' }, ['encrypt']));
  for (const n of ['HKDF', 'PBKDF2']) {
    await t('import ' + n, () => raw(k16, n, ['deriveKey', 'deriveBits'], false)); await t('import extractable ' + n, () => raw(k16, n, ['deriveKey'], true)); await t('import encrypt ' + n, () => raw(k16, n, ['encrypt'], false));
    await t('import jwk ' + n, () => S.importKey('jwk', { kty: 'oct', k: 'AAAA' }, n, false, ['deriveKey'])); await t('import empty ' + n, () => raw(seq(0), n, ['deriveKey'], false)); await t('import no usages ' + n, () => raw(k16, n, [], false));
    await t('export ' + n, async () => S.exportKey('raw', await raw(k16, n, ['deriveKey'], false))); await t('generate ' + n, () => S.generateKey(n, false, ['deriveKey']));
  }
  // JSON Web Key
  const J = (o, a = 'AES-GCM', u = ['decrypt'], x = true) => S.importKey('jwk', { kty: 'oct', k: 'AAECAwQFBgcICQoLDA0ODw', ...o }, a, x, u).then(async (k) => show(k) + (k.extractable ? ' ' + hex(await S.exportKey('raw', k)) : ''));
  await t('jwk', () => J({})); await t('jwk alg', () => J({ alg: 'A128GCM' })); await t('jwk wrong alg', () => J({ alg: 'A256GCM' })); await t('jwk other alg', () => J({ alg: 'A128CBC' })); await t('jwk alg CBC', () => J({ alg: 'A128CBC' }, 'AES-CBC'));
  await t('jwk kty', () => J({ kty: 'RSA' })); await t('jwk no kty', () => J({ kty: undefined })); await t('jwk no k', () => J({ k: undefined })); await t('jwk padded', () => J({ k: 'AAECAwQFBgcICQoLDA0ODw==' })); await t('jwk base64', () => J({ k: 'AAECAwQFBgcICQoLDA0OD+' }));
  await t('jwk short', () => J({ k: 'AAEC' })); await t('jwk bad k', () => J({ k: 'A' })); await t('jwk use', () => J({ use: 'enc' })); await t('jwk use sig', () => J({ use: 'sig' })); await t('jwk ops', () => J({ key_ops: ['decrypt', 'encrypt'] })); await t('jwk ops less', () => J({ key_ops: ['encrypt'] }));
  await t('jwk ops twice', () => J({ key_ops: ['decrypt', 'decrypt'] })); await t('jwk ops unknown', () => J({ key_ops: ['decrypt', 'foo'] })); await t('jwk ext', () => J({ ext: false })); await t('jwk ext not', () => J({ ext: false }, 'AES-GCM', ['decrypt'], false)); await t('jwk kid', () => J({ kid: 7, x: 1 }));
  await t('jwk HMAC', () => J({ alg: 'HS256' }, { name: 'HMAC', hash: 'SHA-256' }, ['sign'])); await t('jwk HMAC alg', () => J({ alg: 'HS1' }, { name: 'HMAC', hash: 'SHA-256' }, ['sign'])); await t('jwk HMAC use', () => J({ use: 'enc' }, { name: 'HMAC', hash: 'SHA-256' }, ['sign']));
  for (const [a, u] of [['AES-CBC', all], ['AES-CTR', ['encrypt']], ['AES-GCM', all], ['AES-KW', ['wrapKey']]]) for (const l of [16, 32]) await t('export jwk ' + a + l, async () => S.exportKey('jwk', await raw(seq(l), a, u)));
  for (const h of ['SHA-1', 'SHA-256', 'SHA-384', 'SHA-512']) await t('export jwk HMAC ' + h, async () => S.exportKey('jwk', await raw(seq(20), { name: 'HMAC', hash: h }, ['verify', 'sign'])));
  await t('export not extractable', async () => S.exportKey('raw', await raw(k16, 'AES-CBC', all, false))); await t('export spki', async () => S.exportKey('spki', await raw(k16, 'AES-CBC', all))); await t('export x', async () => S.exportKey('x', await raw(k16, 'AES-CBC', all))); await t('export no key', () => S.exportKey('raw', {}));
  // Generate
  for (const length of [128, 192, 256, 100, undefined, 65536, -1, '128']) await t('generate ' + length, () => S.generateKey({ name: 'AES-CBC', length }, true, ['encrypt']).then(async (k) => show(k) + ' ' + (await S.exportKey('raw', k)).byteLength));
  for (const hash of ['SHA-1', 'SHA-256', 'SHA-384', 'SHA-512']) await t('generate HMAC ' + hash, () => S.generateKey({ name: 'HMAC', hash }, true, ['sign', 'verify']).then(async (k) => show(k) + ' ' + (await S.exportKey('raw', k)).byteLength));
  await t('generate HMAC 0', () => S.generateKey({ name: 'HMAC', hash: 'SHA-1', length: 0 }, true, ['sign'])); await t('generate HMAC 9', () => S.generateKey({ name: 'HMAC', hash: 'SHA-1', length: 9 }, true, ['sign']).then(async (k) => show(k) + ' ' + (await S.exportKey('raw', k)).byteLength));
  await t('generate no usages', () => S.generateKey({ name: 'AES-CBC', length: 128 }, true, [])); await t('generate sign', () => S.generateKey({ name: 'AES-CBC', length: 128 }, true, ['sign'])); await t('generate name only', () => S.generateKey('AES-CBC', true, ['encrypt']));
  // Encrypt
  const cbc = await raw(k16, 'AES-CBC', all), cbc32 = await raw(k32, 'AES-CBC', all), ctr = await raw(k16, 'AES-CTR', all), gcm = await raw(k32, 'AES-GCM', all), only = await raw(k16, 'AES-CBC', ['decrypt']);
  for (const n of [0, 1, 15, 16, 17, 64]) for (const k of [cbc, cbc32]) await t('cbc ' + n, async () => { const c = await S.encrypt({ name: 'AES-CBC', iv }, k, seq(n)); return hex(c) + ' ' + hex(await S.decrypt({ name: 'aes-cbc', iv }, k, c)); });
  await t('cbc long', async () => S.digest('SHA-1', await S.encrypt({ name: 'AES-CBC', iv }, cbc, seq(100003)))); await t('cbc iv', () => S.encrypt({ name: 'AES-CBC', iv: seq(12) }, cbc, k16)); await t('cbc no iv', () => S.encrypt('AES-CBC', cbc, k16)); await t('cbc iv text', () => S.encrypt({ name: 'AES-CBC', iv: 'a' }, cbc, k16));
  await t('cbc 15 decrypt', () => S.decrypt({ name: 'AES-CBC', iv }, cbc, seq(15))); await t('cbc 0 decrypt', () => S.decrypt({ name: 'AES-CBC', iv }, cbc, seq(0))); await t('cbc bad padding', () => S.decrypt({ name: 'AES-CBC', iv }, cbc, seq(32))); await t('cbc usage', () => S.encrypt({ name: 'AES-CBC', iv }, only, k16)); await t('cbc key of gcm', () => S.encrypt({ name: 'AES-CBC', iv }, gcm, k16));
  await t('cbc not a key', () => S.encrypt({ name: 'AES-CBC', iv }, {}, k16)); await t('encrypt HMAC', () => S.encrypt('HMAC', cbc, k16)); await t('encrypt KW', () => S.encrypt('AES-KW', cbc, k16));
  for (const length of [1, 8, 64, 127, 128]) await t('ctr ' + length, async () => { const a = { name: 'AES-CTR', counter: new Uint8Array(16).fill(255), length }, c = await S.encrypt(a, ctr, seq(32)); return hex(c) + ' ' + hex(await S.decrypt(a, ctr, c)); });
  await t('ctr too long', () => S.encrypt({ name: 'AES-CTR', counter: iv, length: 1 }, ctr, seq(33))); for (const length of [0, 129, 256, undefined]) await t('ctr length ' + length, () => S.encrypt({ name: 'AES-CTR', counter: iv, length }, ctr, seq(3))); await t('ctr counter', () => S.encrypt({ name: 'AES-CTR', counter: seq(15), length: 8 }, ctr, seq(3)));
  for (const n of [0, 1, 12, 16, 60, 128]) await t('gcm iv ' + n, async () => { const a = G({ iv: seq(n), additionalData: seq(5) }), c = await S.encrypt(a, gcm, seq(20)); return hex(c) + ' ' + hex(await S.decrypt(a, gcm, c)); });
  for (const tagLength of [32, 64, 96, 104, 112, 120, 128, 0, 33, 136, 256]) await t('gcm tag ' + tagLength, async () => { const c = await S.encrypt(G({ tagLength }), gcm, seq(5)); return hex(c) + ' ' + hex(await S.decrypt(G({ tagLength }), gcm, c)); });
  await t('gcm wrong', () => S.decrypt(G(), gcm, seq(40))); await t('gcm short', () => S.decrypt(G(), gcm, seq(15))); await t('gcm empty', () => S.encrypt(G(), gcm, seq(0))); await t('gcm no iv', () => S.encrypt('AES-GCM', gcm, k16)); await t('gcm null data', () => S.encrypt(G({ additionalData: null }), gcm, k16)); await t('gcm undefined', () => S.encrypt(G({ additionalData: undefined, tagLength: undefined }), gcm, k16));
  // Sign
  const mac = await raw(k16, { name: 'HMAC', hash: 'SHA-256' }, ['sign', 'verify']); await t('sign', () => S.sign('HMAC', mac, T('abc'))); await t('sign object', () => S.sign({ name: 'hmac', hash: 'SHA-1' }, mac, T('abc')));
  await t('verify', async () => { const s = await S.sign('HMAC', mac, T('abc')), x = new Uint8Array(s.slice(0)); x[3] ^= 1; return [await S.verify('HMAC', mac, s, T('abc')), await S.verify('HMAC', mac, x, T('abc')), await S.verify('HMAC', mac, s.slice(0, 31), T('abc')), await S.verify('HMAC', mac, seq(0), T('abc'))]; });
  await t('sign cbc', () => S.sign('HMAC', cbc, T('abc'))); await t('sign unknown', () => S.sign('AES-CBC', cbc, T('abc')));
  // Derive
  const ikm = B('0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b'), hk = await raw(ikm, 'HKDF', ['deriveKey', 'deriveBits'], false), H = (o = {}) => ({ name: 'HKDF', hash: 'SHA-256', salt: B('000102030405060708090a0b0c'), info: B('f0f1f2f3f4f5f6f7f8f9'), ...o });
  for (const hash of ['SHA-1', 'SHA-256', 'SHA-384', 'SHA-512']) await t('hkdf ' + hash, () => S.deriveBits(H({ hash }), hk, 336)); await t('hkdf empty', () => S.deriveBits(H({ salt: seq(0), info: seq(0) }), hk, 256));
  for (const n of [0, 1, 7, 8, null, undefined, 65280, 65288, -1]) await t('hkdf ' + n, async () => (await S.deriveBits(H(), hk, n)).byteLength); await t('hkdf no length', () => S.deriveBits(H(), hk)); await t('hkdf no info', () => S.deriveBits(H({ info: undefined }), hk, 8)); await t('hkdf no salt', () => S.deriveBits(H({ salt: undefined }), hk, 8)); await t('hkdf no hash', () => S.deriveBits(H({ hash: undefined }), hk, 8));
  await t('hkdf long info', () => S.deriveBits(H({ info: seq(1025) }), hk, 64));
  const pb = await raw(T('password'), 'PBKDF2', ['deriveKey', 'deriveBits'], false), P = (o = {}) => ({ name: 'PBKDF2', hash: 'SHA-256', salt: T('salt'), iterations: 2, ...o });
  for (const hash of ['SHA-1', 'SHA-256', 'SHA-384', 'SHA-512']) await t('pbkdf2 ' + hash, () => S.deriveBits(P({ hash }), pb, 320)); for (const n of [0, 1, 8, null, 40000]) await t('pbkdf2 ' + n, async () => (await S.deriveBits(P(), pb, n)).byteLength);
  for (const iterations of [0, 1, undefined, -1]) await t('pbkdf2 rounds ' + iterations, () => S.deriveBits(P({ iterations }), pb, 128)); await t('derive other key', () => S.deriveBits(P(), hk, 128)); await t('derive usage', async () => S.deriveBits(P(), await raw(k16, 'PBKDF2', ['deriveKey'], false), 128)); await t('derive unknown', () => S.deriveBits({ name: 'AES-CBC' }, hk, 128));
  const D = (type, u, x = true, a = H(), k = hk) => S.deriveKey(a, k, type, x, u).then(async (key) => show(key) + (key.extractable ? ' ' + hex(await S.exportKey('raw', key)) : ''));
  await t('deriveKey gcm', () => D({ name: 'AES-GCM', length: 256 }, ['encrypt', 'decrypt'])); await t('deriveKey cbc', () => D({ name: 'AES-CBC', length: 128 }, ['encrypt'], true, P(), pb)); await t('deriveKey closed', () => D({ name: 'AES-KW', length: 128 }, ['wrapKey'], false)); await t('deriveKey hmac', () => D({ name: 'HMAC', hash: 'SHA-256' }, ['sign'])); await t('deriveKey hmac 256', () => D({ name: 'HMAC', hash: 'SHA-1', length: 256 }, ['sign']));
  await t('deriveKey hmac 9', () => D({ name: 'HMAC', hash: 'SHA-1', length: 9 }, ['sign'])); await t('deriveKey 192', () => D({ name: 'AES-GCM', length: 192 }, ['encrypt'])); await t('deriveKey 100', () => D({ name: 'AES-GCM', length: 100 }, ['encrypt'])); await t('deriveKey no length', () => D('AES-GCM', ['encrypt'])); await t('deriveKey no usages', () => D({ name: 'AES-GCM', length: 128 }, [])); await t('deriveKey hkdf', () => D('HKDF', ['deriveBits'], false));
  await t('deriveKey usage', async () => S.deriveKey(H(), await raw(k16, 'HKDF', ['deriveBits'], false), { name: 'AES-GCM', length: 128 }, true, ['encrypt']));
  // Wrap
  const kw = await raw(B('000102030405060708090a0b0c0d0e0f'), 'AES-KW', ['wrapKey', 'unwrapKey']), data = B('00112233445566778899aabbccddeeff'), inner = await raw(data, 'AES-GCM', ['encrypt', 'decrypt']), closed = await raw(data, 'AES-GCM', ['encrypt'], false);
  await t('wrap kw', () => S.wrapKey('raw', inner, kw, 'AES-KW')); await t('unwrap kw', async () => S.exportKey('raw', await S.unwrapKey('raw', B('1fa68b0a8112b447aef34bd8fb5a7b829d3e862371d2cfe5'), kw, 'AES-KW', 'AES-GCM', true, ['encrypt']))); await t('unwrap kw wrong', () => S.unwrapKey('raw', seq(24), kw, 'AES-KW', 'AES-GCM', true, ['encrypt'])); await t('unwrap kw 23', () => S.unwrapKey('raw', seq(23), kw, 'AES-KW', 'AES-GCM', true, ['encrypt'])); await t('unwrap kw 16', () => S.unwrapKey('raw', seq(16), kw, 'AES-KW', 'AES-GCM', true, ['encrypt']));
  await t('wrap closed', () => S.wrapKey('raw', closed, kw, 'AES-KW')); await t('wrap jwk kw', () => S.wrapKey('jwk', inner, kw, 'AES-KW').then((b) => b.byteLength)); await t('wrap jwk cbc', async () => { const w = await S.wrapKey('jwk', inner, cbc, { name: 'AES-CBC', iv }); return new TextDecoder().decode(await S.decrypt({ name: 'AES-CBC', iv }, cbc, w)) + show(await S.unwrapKey('jwk', w, cbc, { name: 'AES-CBC', iv }, 'AES-GCM', false, ['decrypt'])); });
  await t('wrap gcm', () => S.wrapKey('raw', inner, gcm, G())); await t('wrap usage', () => S.wrapKey('raw', inner, only, { name: 'AES-CBC', iv })); await t('wrap 20', async () => S.wrapKey('raw', await raw(seq(20), { name: 'HMAC', hash: 'SHA-1' }, ['sign']), kw, 'AES-KW')); await t('unwrap jwk no json', async () => S.unwrapKey('jwk', await S.encrypt({ name: 'AES-CBC', iv }, cbc, T('{')), cbc, { name: 'AES-CBC', iv }, 'AES-GCM', true, ['decrypt']));
  // Objects
  const o = { name: 'AES-GCM', iv: seq(12), get tagLength() { out.push('get tagLength'); return 128; }, get additionalData() { out.push('get additionalData'); return undefined; } }; await t('order', () => S.encrypt(o, gcm, seq(1)));
  await t('same objects', () => [mac.algorithm === mac.algorithm, mac.usages === mac.usages, Object.prototype.toString.call(mac), Object.prototype.toString.call(S), S instanceof SubtleCrypto, S === crypto.subtle, Object.keys(mac).length]);
  await t('lengths', () => Object.getOwnPropertyNames(SubtleCrypto.prototype).sort().map((n) => n + (n === 'constructor' ? '' : S[n].length))); await t('new', () => new CryptoKey()); await t('new subtle', () => new SubtleCrypto()); await t('illegal', () => S.digest.call({}, 'SHA-1', k16));
  await t('clone', async () => { const c = structuredClone(mac); return show(c) + hex(await S.sign('HMAC', c, T('abc'))); });
  for (const a of [new Float32Array(1), new DataView(new ArrayBuffer(4)), new Uint8Array(65537), [1], new ArrayBuffer(4), undefined]) await t('random ' + Object.prototype.toString.call(a), () => crypto.getRandomValues(a).length); await t('random none', () => crypto.getRandomValues()); await t('random u16', () => { const a = new Uint16Array(64), r = crypto.getRandomValues(a); return [r === a, a.some((x) => x > 255)]; }); await t('random 65536', () => crypto.getRandomValues(new Uint8Array(65536)).subarray(65000).some((x) => x)); await t('random big', () => crypto.getRandomValues(new BigUint64Array(2)).length);
  out.push('end');
}
let done = false; run().then(() => { done = true; }, (e) => { out.push('broken ' + e); done = true; });
)JS";

constexpr std::string_view kAnswers = R"TEXT(digest "SHA-1" = a9993e364706816aba3e25717850c26c9cd0d89d
digest "sha-256" = ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad
digest "SHA-384" = cb00753f45a35e8bb5a03d699ac65007272c32ab0eded1631a8b605a43ff5bed8086072ba1e7cc2358baeca134c825a7
digest {"name":"SHA-512"} = ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f
digest "MD5" ! NotSupportedError: Failed to execute 'digest' on 'SubtleCrypto': Algorithm: Unrecognized name
digest "" ! NotSupportedError: Failed to execute 'digest' on 'SubtleCrypto': Algorithm: Unrecognized name
digest "SHA256" ! NotSupportedError: Failed to execute 'digest' on 'SubtleCrypto': Algorithm: Unrecognized name
digest view = a9993e364706816aba3e25717850c26c9cd0d89d
digest no data ! TypeError
digest text ! TypeError
digest array ! TypeError
digest {} ! TypeError
import "AES-CBC" 16 = secret/true/{"name":"AES-CBC","length":128}/encrypt,decrypt
import "AES-CBC" 32 = secret/true/{"name":"AES-CBC","length":256}/encrypt,decrypt
import "aes-ctr" 16 = secret/true/{"name":"AES-CTR","length":128}/encrypt,decrypt
import "aes-ctr" 32 = secret/true/{"name":"AES-CTR","length":256}/encrypt,decrypt
import "AES-GCM" 16 = secret/true/{"name":"AES-GCM","length":128}/encrypt,decrypt
import "AES-GCM" 32 = secret/true/{"name":"AES-GCM","length":256}/encrypt,decrypt
import {"name":"AES-GCM","length":128} 16 = secret/true/{"name":"AES-GCM","length":128}/encrypt,decrypt
import {"name":"AES-GCM","length":128} 32 = secret/true/{"name":"AES-GCM","length":256}/encrypt,decrypt
import KW = secret/true/{"name":"AES-KW","length":128}/wrapKey,unwrapKey
import KW encrypt ! SyntaxError: Cannot create a key using the specified key usages.
import 15 ! DataError: AES key data must be 128, 192 or 256 bits
import 24 = secret/true/{"name":"AES-CBC","length":192}/encrypt,decrypt,wrapKey,unwrapKey
import 0 ! DataError: AES key data must be 128, 192 or 256 bits
import u32 = 010000000200000003000000ffffffff
import no usages ! SyntaxError: Usages cannot be empty when creating a key.
import sign ! SyntaxError: Cannot create a key using the specified key usages.
import bad usage ! TypeError
import bad format ! TypeError
import spki ! NotSupportedError: Unsupported import key format for algorithm
import raw text ! TypeError
import raw jwk ! TypeError
import jwk bytes ! TypeError
import unknown ! NotSupportedError: Failed to execute 'importKey' on 'SubtleCrypto': Algorithm: Unrecognized name
import no name ! TypeError
import 4 arguments ! TypeError
import null ! NotSupportedError: Failed to execute 'importKey' on 'SubtleCrypto': Algorithm: Unrecognized name
digest as key ! NotSupportedError: Failed to execute 'importKey' on 'SubtleCrypto': SHA-1: Unsupported operation: importKey
import HMAC = secret/true/{"name":"HMAC","hash":{"name":"SHA-256"},"length":128}/sign,verify
import HMAC no hash ! TypeError
import HMAC MD5 ! NotSupportedError: Failed to execute 'importKey' on 'SubtleCrypto': HMAC: hash: Algorithm: Unrecognized name
import HMAC empty ! DataError: HMAC key data must not be empty
import HMAC 0 ! DataError: The optional HMAC key length must be shorter than the key data, and by no more than 7 bits.
import HMAC 1 ! DataError: The optional HMAC key length must be shorter than the key data, and by no more than 7 bits.
import HMAC 120 ! DataError: The optional HMAC key length must be shorter than the key data, and by no more than 7 bits.
import HMAC 121 = "secret/true/{\"name\":\"HMAC\",\"hash\":{\"name\":\"SHA-1\"},\"length\":121}/sign ffffffffffffffffffffffffffffff80"
import HMAC 127 = "secret/true/{\"name\":\"HMAC\",\"hash\":{\"name\":\"SHA-1\"},\"length\":127}/sign fffffffffffffffffffffffffffffffe"
import HMAC 128 = "secret/true/{\"name\":\"HMAC\",\"hash\":{\"name\":\"SHA-1\"},\"length\":128}/sign ffffffffffffffffffffffffffffffff"
import HMAC 129 ! DataError: The optional HMAC key length must be shorter than the key data, and by no more than 7 bits.
import HMAC encrypt ! SyntaxError: Cannot create a key using the specified key usages.
import HKDF = secret/false/{"name":"HKDF"}/deriveKey,deriveBits
import extractable HKDF ! SyntaxError: KDF keys must set extractable=false
import encrypt HKDF ! SyntaxError: Cannot create a key using the specified key usages.
import jwk HKDF ! NotSupportedError: Unsupported import key format for algorithm
import empty HKDF = secret/false/{"name":"HKDF"}/deriveKey
import no usages HKDF ! SyntaxError: Usages cannot be empty when creating a key.
export HKDF ! InvalidAccessError: Failed to execute 'exportKey' on 'SubtleCrypto': key is not extractable
generate HKDF ! NotSupportedError: Failed to execute 'generateKey' on 'SubtleCrypto': HKDF: Unsupported operation: generateKey
import PBKDF2 = secret/false/{"name":"PBKDF2"}/deriveKey,deriveBits
import extractable PBKDF2 ! SyntaxError: KDF keys must set extractable=false
import encrypt PBKDF2 ! SyntaxError: Cannot create a key using the specified key usages.
import jwk PBKDF2 ! NotSupportedError: Unsupported import key format for algorithm
import empty PBKDF2 = secret/false/{"name":"PBKDF2"}/deriveKey
import no usages PBKDF2 ! SyntaxError: Usages cannot be empty when creating a key.
export PBKDF2 ! InvalidAccessError: Failed to execute 'exportKey' on 'SubtleCrypto': key is not extractable
generate PBKDF2 ! NotSupportedError: Failed to execute 'generateKey' on 'SubtleCrypto': PBKDF2: Unsupported operation: generateKey
jwk = "secret/true/{\"name\":\"AES-GCM\",\"length\":128}/decrypt 000102030405060708090a0b0c0d0e0f"
jwk alg = "secret/true/{\"name\":\"AES-GCM\",\"length\":128}/decrypt 000102030405060708090a0b0c0d0e0f"
jwk wrong alg ! DataError: The JWK "k" member did not include the right length of key data for the given algorithm.
jwk other alg ! DataError: The JWK "alg" member was inconsistent with that specified by the Web Crypto call
jwk alg CBC = "secret/true/{\"name\":\"AES-CBC\",\"length\":128}/decrypt 000102030405060708090a0b0c0d0e0f"
jwk kty ! DataError: The JWK "kty" member was not "oct"
jwk no kty ! DataError: The required JWK member "kty" was missing
jwk no k ! DataError: The required JWK member "k" was missing
jwk padded ! DataError: The JWK member "k" could not be base64url decoded or contained padding
jwk base64 ! DataError: The JWK member "k" could not be base64url decoded or contained padding
jwk short ! DataError: AES key data must be 128, 192 or 256 bits
jwk bad k ! DataError: The JWK member "k" could not be base64url decoded or contained padding
jwk use = "secret/true/{\"name\":\"AES-GCM\",\"length\":128}/decrypt 000102030405060708090a0b0c0d0e0f"
jwk use sig ! DataError: The JWK "use" member was inconsistent with that specified by the Web Crypto call. The JWK usage must be a superset of those requested
jwk ops = "secret/true/{\"name\":\"AES-GCM\",\"length\":128}/decrypt 000102030405060708090a0b0c0d0e0f"
jwk ops less ! DataError: The JWK "key_ops" member was inconsistent with that specified by the Web Crypto call. The JWK usage must be a superset of those requested
jwk ops twice ! DataError: The "key_ops" member of the JWK dictionary contains duplicate usages.
jwk ops unknown = "secret/true/{\"name\":\"AES-GCM\",\"length\":128}/decrypt 000102030405060708090a0b0c0d0e0f"
jwk ext ! DataError: The "ext" member of the JWK dictionary is inconsistent what that specified by the Web Crypto call
jwk ext not = "secret/false/{\"name\":\"AES-GCM\",\"length\":128}/decrypt"
jwk kid = "secret/true/{\"name\":\"AES-GCM\",\"length\":128}/decrypt 000102030405060708090a0b0c0d0e0f"
jwk HMAC = "secret/true/{\"name\":\"HMAC\",\"hash\":{\"name\":\"SHA-256\"},\"length\":128}/sign 000102030405060708090a0b0c0d0e0f"
jwk HMAC alg ! DataError: The JWK "alg" member was inconsistent with that specified by the Web Crypto call
jwk HMAC use ! DataError: The JWK "use" member was inconsistent with that specified by the Web Crypto call. The JWK usage must be a superset of those requested
export jwk AES-CBC16 = {"alg":"A128CBC","ext":true,"k":"AAECAwQFBgcICQoLDA0ODw","key_ops":["encrypt","decrypt","wrapKey","unwrapKey"],"kty":"oct"}
export jwk AES-CBC32 = {"alg":"A256CBC","ext":true,"k":"AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdHh8","key_ops":["encrypt","decrypt","wrapKey","unwrapKey"],"kty":"oct"}
export jwk AES-CTR16 = {"alg":"A128CTR","ext":true,"k":"AAECAwQFBgcICQoLDA0ODw","key_ops":["encrypt"],"kty":"oct"}
export jwk AES-CTR32 = {"alg":"A256CTR","ext":true,"k":"AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdHh8","key_ops":["encrypt"],"kty":"oct"}
export jwk AES-GCM16 = {"alg":"A128GCM","ext":true,"k":"AAECAwQFBgcICQoLDA0ODw","key_ops":["encrypt","decrypt","wrapKey","unwrapKey"],"kty":"oct"}
export jwk AES-GCM32 = {"alg":"A256GCM","ext":true,"k":"AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdHh8","key_ops":["encrypt","decrypt","wrapKey","unwrapKey"],"kty":"oct"}
export jwk AES-KW16 = {"alg":"A128KW","ext":true,"k":"AAECAwQFBgcICQoLDA0ODw","key_ops":["wrapKey"],"kty":"oct"}
export jwk AES-KW32 = {"alg":"A256KW","ext":true,"k":"AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdHh8","key_ops":["wrapKey"],"kty":"oct"}
export jwk HMAC SHA-1 = {"alg":"HS1","ext":true,"k":"AAECAwQFBgcICQoLDA0ODxAREhM","key_ops":["sign","verify"],"kty":"oct"}
export jwk HMAC SHA-256 = {"alg":"HS256","ext":true,"k":"AAECAwQFBgcICQoLDA0ODxAREhM","key_ops":["sign","verify"],"kty":"oct"}
export jwk HMAC SHA-384 = {"alg":"HS384","ext":true,"k":"AAECAwQFBgcICQoLDA0ODxAREhM","key_ops":["sign","verify"],"kty":"oct"}
export jwk HMAC SHA-512 = {"alg":"HS512","ext":true,"k":"AAECAwQFBgcICQoLDA0ODxAREhM","key_ops":["sign","verify"],"kty":"oct"}
export not extractable ! InvalidAccessError: Failed to execute 'exportKey' on 'SubtleCrypto': key is not extractable
export spki ! NotSupportedError: Unsupported export key format for algorithm
export x ! TypeError
export no key ! TypeError
generate 128 = "secret/true/{\"name\":\"AES-CBC\",\"length\":128}/encrypt 16"
generate 192 = "secret/true/{\"name\":\"AES-CBC\",\"length\":192}/encrypt 24"
generate 256 = "secret/true/{\"name\":\"AES-CBC\",\"length\":256}/encrypt 32"
generate 100 ! OperationError: AES key length must be 128, 192 or 256 bits
generate undefined ! TypeError
generate 65536 ! TypeError
generate -1 ! TypeError
generate 128 = "secret/true/{\"name\":\"AES-CBC\",\"length\":128}/encrypt 16"
generate HMAC SHA-1 = "secret/true/{\"name\":\"HMAC\",\"hash\":{\"name\":\"SHA-1\"},\"length\":512}/sign,verify 64"
generate HMAC SHA-256 = "secret/true/{\"name\":\"HMAC\",\"hash\":{\"name\":\"SHA-256\"},\"length\":512}/sign,verify 64"
generate HMAC SHA-384 = "secret/true/{\"name\":\"HMAC\",\"hash\":{\"name\":\"SHA-384\"},\"length\":1024}/sign,verify 128"
generate HMAC SHA-512 = "secret/true/{\"name\":\"HMAC\",\"hash\":{\"name\":\"SHA-512\"},\"length\":1024}/sign,verify 128"
generate HMAC 0 ! OperationError: HMAC key length must not be zero
generate HMAC 9 = "secret/true/{\"name\":\"HMAC\",\"hash\":{\"name\":\"SHA-1\"},\"length\":9}/sign 2"
generate no usages ! SyntaxError: Usages cannot be empty when creating a key.
generate sign ! SyntaxError: Cannot create a key using the specified key usages.
generate name only ! TypeError
cbc 0 = "a82eb5a05312bb3bd0654452081202cd "
cbc 0 = "f795f6e8802fd151a021a41150d4ab69 "
cbc 1 = "a4c09c8bb7bff96b75b2f9dc2c8e47ba 00"
cbc 1 = "27c79c23f3c85065211899950ed4f9e6 00"
cbc 15 = "6b531a930dc927b3ecab87d5496dd093 000102030405060708090a0b0c0d0e"
cbc 15 = "1f61be239c5d0cabe569374256dc186a 000102030405060708090a0b0c0d0e"
cbc 16 = "c7bb70685ab7beedc87a3ecd1f2ac5c695cb0cf3f20e364526ee7eb38c31d217 000102030405060708090a0b0c0d0e0f"
cbc 16 = "1b4dd132a4c840a32931649f08e9c042985b1fb5e74e2c0e0b11b22b9c0aba1d 000102030405060708090a0b0c0d0e0f"
cbc 17 = "c7bb70685ab7beedc87a3ecd1f2ac5c68f09c810929c033f0f6e729c0fedef71 000102030405060708090a0b0c0d0e0f10"
cbc 17 = "1b4dd132a4c840a32931649f08e9c04211b5036510af76b529686e2f13d1fe87 000102030405060708090a0b0c0d0e0f10"
cbc 64 = "c7bb70685ab7beedc87a3ecd1f2ac5c651d5e17e50f4d14095a841b11589eb94abf6a41c56cad9e12cf16dc942a2c6adad3d607f860ee976a18497b0b44ea37fcf7153af8827bed3ceda53f6aeed377a 000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f202122232425262728292a2b2c2d2e2f303132333435363738393a3b3c3d3e3f"
cbc 64 = "1b4dd132a4c840a32931649f08e9c042097899abe7ae5b31fbe063c45c9287b248d94c83a5b7217cd0c16a1fc65c6c42d19cf92877522f0a2e5dd4f00775b1adac27227b6c44217e17fb80cb6613e74e 000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f202122232425262728292a2b2c2d2e2f303132333435363738393a3b3c3d3e3f"
cbc long = 45acb43a7ac8eba90e89ad8c13e57c6ad0f01b10
cbc iv ! OperationError: The "iv" has an unexpected length -- must be 16 bytes
cbc no iv ! TypeError
cbc iv text ! TypeError
cbc 15 decrypt ! OperationError: 
cbc 0 decrypt ! OperationError: 
cbc bad padding ! OperationError: 
cbc usage ! InvalidAccessError: key.usages does not permit this operation
cbc key of gcm ! InvalidAccessError: key.algorithm does not match that of operation
cbc not a key ! TypeError
encrypt HMAC ! NotSupportedError: Failed to execute 'encrypt' on 'SubtleCrypto': HMAC: Unsupported operation: encrypt
encrypt KW ! NotSupportedError: Failed to execute 'encrypt' on 'SubtleCrypto': AES-KW: Unsupported operation: encrypt
ctr 1 = "3c451d31ca0284246cdea892025db51ca6a4d0cb399ec218d757c2efb27389f1 000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f"
ctr 8 = "3c451d31ca0284246cdea892025db51c80cde269668303af4b63b0e08ca5f29c 000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f"
ctr 64 = "3c451d31ca0284246cdea892025db51c35c5fb5ba94b0481b7d9a59c15476c57 000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f"
ctr 127 = "3c451d31ca0284246cdea892025db51c5388453fc2ff4556a0ca426dbb1494e8 000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f"
ctr 128 = "3c451d31ca0284246cdea892025db51cd6b02924939a4d9577569b79bdd5c666 000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f"
ctr too long ! DataError: The input is too large for the counter length.
ctr length 0 ! OperationError: The "length" member must be >= 1 and <= 128
ctr length 129 ! OperationError: The "length" member must be >= 1 and <= 128
ctr length 256 ! TypeError
ctr length undefined ! TypeError
ctr counter ! OperationError: The "counter" has an unexpected length -- must be 16 bytes
gcm iv 0 ! OperationError: 
gcm iv 1 = "be893e404a274260865fb161ffa43a990eafa3530358701e95b50cee29aec151e5628b3b 000102030405060708090a0b0c0d0e0f10111213"
gcm iv 12 = "4703d418c1e0c41c85489d80bde4766293c795276ca4eb9defa9e586121b3490e083a798 000102030405060708090a0b0c0d0e0f10111213"
gcm iv 16 = "676da2753de14c2f95f6d12259a922bc44a279b24bc8b15e121846a1e10b4b17d79ed73f 000102030405060708090a0b0c0d0e0f10111213"
gcm iv 60 = "4ec08c97bd76c0fee9082cd33e43eac4aa8eabb12b92f8dc59f7eae8b67d6ce36de3fba0 000102030405060708090a0b0c0d0e0f10111213"
gcm iv 128 = "9ad7e2273524ca5a0c4e2b14b490e7e59de105c303b16cd508fc6561d2e1fb8c9197a9eb 000102030405060708090a0b0c0d0e0f10111213"
gcm tag 32 = "4703d418c13ff5f1c2 0001020304"
gcm tag 64 = "4703d418c13ff5f1c216bca17d 0001020304"
gcm tag 96 = "4703d418c13ff5f1c216bca17dd2656c94 0001020304"
gcm tag 104 = "4703d418c13ff5f1c216bca17dd2656c94a4 0001020304"
gcm tag 112 = "4703d418c13ff5f1c216bca17dd2656c94a467 0001020304"
gcm tag 120 = "4703d418c13ff5f1c216bca17dd2656c94a467a2 0001020304"
gcm tag 128 = "4703d418c13ff5f1c216bca17dd2656c94a467a250 0001020304"
gcm tag 0 ! OperationError: The tag length is invalid: Must be 32, 64, 96, 104, 112, 120, or 128 bits
gcm tag 33 ! OperationError: The tag length is invalid: Must be 32, 64, 96, 104, 112, 120, or 128 bits
gcm tag 136 ! OperationError: The tag length is invalid: Must be 32, 64, 96, 104, 112, 120, or 128 bits
gcm tag 256 ! TypeError
gcm wrong ! OperationError: 
gcm short ! OperationError: The provided data is too small
gcm empty = f4c2db1dc38805a37b92171c5d0a81cc
gcm no iv ! TypeError
gcm null data ! TypeError
gcm undefined = 4703d418c1e0c41c85489d80bde47662ed395508276ff660850d12d3e755eba5
sign = d601cc177559b0248459787f7e804ed7f27689b5995c59b661802d9682fdf8d2
sign object = d601cc177559b0248459787f7e804ed7f27689b5995c59b661802d9682fdf8d2
verify = [true,false,false,false]
sign cbc ! InvalidAccessError: key.algorithm does not match that of operation
sign unknown ! NotSupportedError: Failed to execute 'sign' on 'SubtleCrypto': AES-CBC: Unsupported operation: sign
hkdf SHA-1 = d6000ffb5b50bd3970b260017798fb9c8df9ce2e2c16b6cd709cca07dc3cf9cf26d6c6d750d0aaf5ac94
hkdf SHA-256 = 3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c5db02d56ecc4c5bf34007208d5b887185865
hkdf SHA-384 = 9b5097a86038b805309076a44b3a9f38063e25b516dcbf369f394cfab43685f748b6457763e4f0204fc5
hkdf SHA-512 = 832390086cda71fb47625bb5ceb168e4c8e26a1a16ed34d9fc7fe92c1481579338da362cb8d9f925d7cb
hkdf empty = 8da4e775a563c18f715f802a063c5a31b8a11f5c5ee1879ec3454e5f3c738d2d
hkdf 0 = 0
hkdf 1 ! OperationError: The length provided for HKDF is not a multiple of 8 bits.
hkdf 7 ! OperationError: The length provided for HKDF is not a multiple of 8 bits.
hkdf 8 = 1
hkdf null ! OperationError: No length was specified for the HKDF Derive Bits operation.
hkdf undefined ! OperationError: No length was specified for the HKDF Derive Bits operation.
hkdf 65280 = 8160
hkdf 65288 ! OperationError: The length provided for HKDF is too large.
hkdf -1 ! OperationError: The length provided for HKDF is not a multiple of 8 bits.
hkdf no length ! OperationError: No length was specified for the HKDF Derive Bits operation.
hkdf no info ! TypeError
hkdf no salt ! TypeError
hkdf no hash ! TypeError
hkdf long info = 83715b94006a95c0
pbkdf2 SHA-1 = ea6c014dc72d6f8ccd1ed92ace1d41f0d8de8957cae93136266537a8d7bf4b76c51094cc1ae010b1
pbkdf2 SHA-256 = ae4d0c95af6b46d32d0adff928f06dd02a303f8ef3c251dfd6e2d85a95474c43830651afcb5c862f
pbkdf2 SHA-384 = 54f775c6d790f21930459162fc535dbf04a939185127016a04176a0730c6f1f4fb48832ad1261baa
pbkdf2 SHA-512 = e1d9c16aa681708a45f5c7c4e215ceb66e011a2e9f0040713f18aefdb866d53cf76cab2868a39b9f
pbkdf2 0 = 0
pbkdf2 1 ! OperationError: Length for PBKDF2 key derivation must be a multiple of 8 bits.
pbkdf2 8 = 1
pbkdf2 null ! OperationError: No length was specified for the PBKDF2 Derive Bits operation.
pbkdf2 40000 = 5000
pbkdf2 rounds 0 ! OperationError: PBKDF2 requires iterations > 0
pbkdf2 rounds 1 = 120fb6cffcf8b32c43e7225256c4f837
pbkdf2 rounds undefined ! TypeError
pbkdf2 rounds -1 ! TypeError
derive other key ! InvalidAccessError: key.algorithm does not match that of operation
derive usage ! InvalidAccessError: key.usages does not permit this operation
derive unknown ! NotSupportedError: Failed to execute 'deriveBits' on 'SubtleCrypto': AES-CBC: Unsupported operation: deriveBits
deriveKey gcm = "secret/true/{\"name\":\"AES-GCM\",\"length\":256}/encrypt,decrypt 3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c5db02d56ecc4c5bf"
deriveKey cbc = "secret/true/{\"name\":\"AES-CBC\",\"length\":128}/encrypt ae4d0c95af6b46d32d0adff928f06dd0"
deriveKey closed = "secret/false/{\"name\":\"AES-KW\",\"length\":128}/wrapKey"
deriveKey hmac = "secret/true/{\"name\":\"HMAC\",\"hash\":{\"name\":\"SHA-256\"},\"length\":512}/sign 3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c5db02d56ecc4c5bf34007208d5b887185865b4b0a85a993b89b9b65683d60f0106d28fff039d0b6f"
deriveKey hmac 256 = "secret/true/{\"name\":\"HMAC\",\"hash\":{\"name\":\"SHA-1\"},\"length\":256}/sign 3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c5db02d56ecc4c5bf"
deriveKey hmac 9 ! OperationError: The length provided for HKDF is not a multiple of 8 bits.
deriveKey 192 = "secret/true/{\"name\":\"AES-GCM\",\"length\":192}/encrypt 3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c"
deriveKey 100 ! OperationError: AES key length must be 128, 192 or 256 bits
deriveKey no length ! TypeError
deriveKey no usages ! SyntaxError: Usages cannot be empty when creating a key.
deriveKey hkdf ! OperationError: No length was specified for the HKDF Derive Bits operation.
deriveKey usage ! InvalidAccessError: key.usages does not permit this operation
wrap kw = 1fa68b0a8112b447aef34bd8fb5a7b829d3e862371d2cfe5
unwrap kw = 00112233445566778899aabbccddeeff
unwrap kw wrong ! OperationError: 
unwrap kw 23 ! OperationError: The provided data is too small
unwrap kw 16 ! OperationError: The provided data is too small
wrap closed ! InvalidAccessError: key is not extractable
wrap jwk kw ! OperationError: The AES-KW input data length is invalid: not a multiple of 8 bytes
wrap jwk cbc = "{\"alg\":\"A128GCM\",\"ext\":true,\"k\":\"ABEiM0RVZneImaq7zN3u_w\",\"key_ops\":[\"encrypt\",\"decrypt\"],\"kty\":\"oct\"}secret/false/{\"name\":\"AES-GCM\",\"length\":128}/decrypt"
wrap gcm = 4713f42881b0a46c05d83d307d3496920f349082a0c8a0135ac74a878496cce4
wrap usage ! InvalidAccessError: key.usages does not permit this operation
wrap 20 ! OperationError: The AES-KW input data length is invalid: not a multiple of 8 bytes
unwrap jwk no json ! DataError: JWK input could not be parsed to a JSON dictionary
get additionalData
get tagLength
order = 47e21e7614fe81b8503617cc0c094e7b79
same objects = [true,true,"[object CryptoKey]","[object SubtleCrypto]",true,true,0]
lengths = ["constructor","decrypt3","deriveBits2","deriveKey5","digest2","encrypt3","exportKey2","generateKey3","importKey5","sign3","unwrapKey7","verify4","wrapKey4"]
new ! TypeError
new subtle ! TypeError
illegal ! TypeError
clone = "secret/true/{\"name\":\"HMAC\",\"hash\":{\"name\":\"SHA-256\"},\"length\":128}/sign,verifyd601cc177559b0248459787f7e804ed7f27689b5995c59b661802d9682fdf8d2"
random [object Float32Array] ! TypeMismatchError: Failed to execute 'getRandomValues' on 'Crypto': The provided ArrayBufferView is of type 'Float32', which is not an integer array type.
random [object DataView] ! TypeMismatchError: Failed to execute 'getRandomValues' on 'Crypto': The provided ArrayBufferView is of type 'DataView', which is not an integer array type.
random [object Uint8Array] ! QuotaExceededError: Failed to execute 'getRandomValues' on 'Crypto': The ArrayBufferView's byte length (65537) exceeds the number of bytes of entropy available via this API (65536).
random [object Array] ! TypeError
random [object ArrayBuffer] ! TypeError
random [object Undefined] ! TypeError
random none ! TypeError
random u16 = [true,true]
random 65536 = true
random big = 2
end)TEXT";

std::string eval(brwsr::Browser& browser, const std::string& code) {
    std::string res, err;
    return browser.js_engine().eval(code, &res, &err) ? res : "error: " + err;
}

std::string_view take_line(std::string_view& text) {
    const size_t end = std::min(text.find('\n'), text.size());
    const std::string_view line = text.substr(0, end);
    text.remove_prefix(std::min(end + 1, text.size()));
    return line;
}

} // namespace

void run_web_crypto_tests() {
    brwsr::Browser browser(800, 600, true);
    browser.load_html("<!doctype html><body></body>", brwsr::Url::parse("http://127.0.0.1:1/page"));
    eval(browser, kCases);
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (eval(browser, "done") != "true" && std::chrono::steady_clock::now() < end) browser.tick_frame(true, 0.016f);
    const std::string all = eval(browser, "out.join('\\n')");
    std::string_view got = all, want = kAnswers;
    while (!got.empty() || !want.empty()) {
        const std::string_view a = take_line(got), b = take_line(want);
        CHECK(a == b);
        if (a != b) std::printf("  %.*s\n  instead of %.*s\n", static_cast<int>(a.size()), a.data(), static_cast<int>(b.size()), b.data());
    }
    // Only what comes over a safe line gets more than random numbers
    browser.load_html("<!doctype html><body></body>", brwsr::Url::parse("http://example.com/"));
    CHECK(eval(browser, "[typeof crypto.getRandomValues, typeof crypto.subtle, typeof crypto.randomUUID, typeof CryptoKey, typeof SubtleCrypto].join()") ==
          "function,undefined,undefined,undefined,undefined");
}
