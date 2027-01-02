// Web Cryptography: crypto, crypto.subtle and CryptoKey, over webcrypto.h
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
// Part of kWebApiPrelude in js_engine.cc

R"JS(
  // Each window has these interfaces and objects for itself: `W` takes them, `own` is the global object of a frame
  const _cryptoParts = (W, own) => {
  const TypeError = (own || G).TypeError;
  // --- Interfaces ---
  const _noKey = (key) => { if (key !== _make) throw new TypeError('Illegal constructor'); };
  const _usageOrder = ['encrypt', 'decrypt', 'sign', 'verify', 'deriveKey', 'deriveBits', 'wrapKey', 'unwrapKey'];
  class CryptoKey {
    // `own` is what the key is, `algorithm` and `usages` are the copies that a page sees and may change
    constructor(make, own) {
      _noKey(make);
      this._own = own; this._type = own.type; this._extractable = own.extractable;
      this._algorithm = { ...own.algorithm, ...(own.algorithm.hash && { hash: { ...own.algorithm.hash } }) };
      this._usages = [...own.usages];
    }
  }
  _members(CryptoKey, 'type extractable algorithm usages');
  class SubtleCrypto { constructor() { _noKey(arguments[0]); } }
  class Crypto { constructor() { _noKey(arguments[0]); } }
  const _crypto = new Crypto(_make), _subtle = new SubtleCrypto(_make);

  // --- Web IDL ---
  const _jsonParse = JSON.parse, _jsonText = JSON.stringify, _isView = ArrayBuffer.isView;
  const _utf8Of = (text) => new Uint8Array(_H.__brwsr_utf8_to_bytes(text)), _copyBytes = (v) => new Uint8Array(_H.__brwsr_crypto_copy_ab(v) || 0);
  const _viewKind = Object.getOwnPropertyDescriptor(Object.getPrototypeOf(Uint8Array.prototype), Symbol.toStringTag).get;
  const _dataView = ['buffer', 'byteOffset', 'byteLength'].map((name) => Object.getOwnPropertyDescriptor(DataView.prototype, name).get);
  const _viewBuffer = Object.getOwnPropertyDescriptor(Object.getPrototypeOf(Uint8Array.prototype), 'buffer').get;
  // A BufferSource as a copy of its bytes, or undefined if `v` is none
  const _sourceBytes = (v) => {
    if (!_isView(v)) return _isPlainBuffer(v) ? _copyBytes(v) : undefined;
    const typed = _viewKind.call(v) !== undefined;
    if (!_isPlainBuffer(typed ? _viewBuffer.call(v) : _dataView[0].call(v))) return undefined; // shared memory
    return _copyBytes(typed ? v : new Uint8Array(..._dataView.map((get) => get.call(v))));
  };
  const _cryptoError = (text, name) => new G.DOMException(text, name);
  const _bytesArgument = (v, where, n) => {
    const bytes = _sourceBytes(v);
    if (!bytes) throw new TypeError(where + 'parameter ' + n + " is not of type 'BufferSource'.");
    return bytes;
  };
  const _keyArgument = (v, where, n) => {
    if (!v || typeof v !== 'object' || !v._own || !v._own.raw) throw new TypeError(where + 'parameter ' + n + " is not of type 'CryptoKey'.");
    return v._own; // also of a key from another window
  };
  const _formatArgument = (v, where) => {
    v = `${v}`;
    if (!['raw', 'spki', 'pkcs8', 'jwk'].includes(v)) throw new TypeError(where + "The provided value '" + v + "' is not a valid enum value of type KeyFormat.");
    return v;
  };
  const _sequence = (v, where, what) => {
    if ((typeof v !== 'object' && typeof v !== 'function') || !v || v[Symbol.iterator] == null) throw new TypeError(where + what + ' cannot be converted to a sequence.');
    return Array.from(v, (x) => `${x}`);
  };
  const _usagesArgument = (v, where) => {
    const given = _sequence(v, where, 'The provided value');
    for (const u of given) if (!_usageOrder.includes(u)) throw new TypeError(where + "The provided value '" + u + "' is not a valid enum value of type KeyUsage.");
    return _usageOrder.filter((u) => given.includes(u));
  };

  // --- Algorithms ---
  // What converts the members of their parameters, in the order of Web IDL; a `?` stands before those that may be missing
  const _integer = (max) => (v, where) => {
    const n = Math.trunc(Number(v));
    if (!(n >= 0 && n <= max)) throw new TypeError(where + 'Outside of numeric range');
    return n;
  };
  const _octet = _integer(0xFF), _short = _integer(0xFFFF), _long = _integer(0xFFFFFFFF);
  const _bufferMember = (v, where) => {
    const bytes = _sourceBytes(v);
    if (!bytes) throw new TypeError(where + 'Not a BufferSource');
    return bytes;
  };
  const _hashMember = (v, where) => _normalize('digest', v, where).name;
  const _aes = (modes) => ({ generateKey: { length: _short }, importKey: {}, keyLength: { length: _short }, ...modes });
  const _hashed = { hash: _hashMember, '?length': _long };
  const _gcm = { '?additionalData': _bufferMember, iv: _bufferMember, '?tagLength': _octet };
  const _ctr = { counter: _bufferMember, length: _octet }, _cbc = { iv: _bufferMember };
  const _derived = (params) => ({ importKey: {}, keyLength: {}, deriveBits: { hash: _hashMember, ...params } });
  const _cryptoAlgorithms = {
    'SHA-1': { digest: {} }, 'SHA-256': { digest: {} }, 'SHA-384': { digest: {} }, 'SHA-512': { digest: {} },
    'AES-CBC': _aes({ encrypt: _cbc, decrypt: _cbc }), 'AES-CTR': _aes({ encrypt: _ctr, decrypt: _ctr }), 'AES-GCM': _aes({ encrypt: _gcm, decrypt: _gcm }),
    'AES-KW': _aes({ wrapKey: {}, unwrapKey: {} }),
    HMAC: { sign: {}, verify: {}, generateKey: _hashed, importKey: _hashed, keyLength: _hashed },
    HKDF: _derived({ info: _bufferMember, salt: _bufferMember }), PBKDF2: _derived({ iterations: _long, salt: _bufferMember }),
  };
  const _cryptoNames = new Map(Object.keys(_cryptoAlgorithms).map((name) => [name.toLowerCase(), name]));
  const _asciiLower = (s) => s.replace(/[A-Z]+/g, (c) => c.toLowerCase());
  // "Normalize an algorithm": its name as registered, and the parameters of the operation `op`
  function _normalize(op, given, where) {
    const object = (typeof given === 'object' || typeof given === 'function') && given !== null;
    const wanted = object ? given.name : given;
    if (object && wanted === undefined) throw new TypeError(where + 'Algorithm: name: Missing or not a string');
    const name = _cryptoNames.get(_asciiLower(`${wanted}`));
    if (!name) throw _cryptoError(where + 'Algorithm: Unrecognized name', 'NotSupportedError');
    const members = _cryptoAlgorithms[name][op];
    if (!members) throw _cryptoError(where + name + ': Unsupported operation: ' + op, 'NotSupportedError');
    const out = { __proto__: null, name };
    for (let key in members) {
      const convert = members[key], optional = key[0] === '?';
      if (optional) key = key.slice(1);
      const value = object ? given[key] : undefined, at = where + name + ': ' + key + ': ';
      if (value !== undefined) out[key] = convert(value, at);
      else if (!optional) throw new TypeError(at + 'Missing required property');
    }
    return out;
  }

  // --- Operations ---
  const _blockBits = { 'SHA-1': 512, 'SHA-256': 512, 'SHA-384': 1024, 'SHA-512': 1024 };
  const _operation = (text = '') => _cryptoError(text, 'OperationError'), _dataError = (text) => _cryptoError(text, 'DataError');
  // Long ones are done by another thread
  const _cryptoRun = async (op, o) => {
    let result = _H.__brwsr_crypto_run(op, o.hash, o.key, o.param, o.extra, o.data, o.number, o.length);
    if (typeof result === 'number') {
      const job = result;
      await new Promise((resolve) => { _jobs.set(job, resolve); });
      result = _H.__brwsr_crypto_take(job);
    }
    if (!result) throw _operation();
    return result;
  };
  // (algorithm, own key, 'encrypt' or 'decrypt', bytes)
  const _cipher = (a, key, op, data) => {
    const un = op === 'decrypt' ? 'un' : '', raw = key.raw;
    if (a.name === 'AES-CBC') {
      if (a.iv.length !== 16) throw _operation('The "iv" has an unexpected length -- must be 16 bytes');
      return _cryptoRun(un + 'cbc', { key: raw, param: a.iv, data });
    }
    if (a.name === 'AES-CTR') {
      if (a.counter.length !== 16) throw _operation('The "counter" has an unexpected length -- must be 16 bytes');
      if (a.length < 1 || a.length > 128) throw _operation('The "length" member must be >= 1 and <= 128');
      if (Math.ceil(data.length / 16) > 2 ** a.length) throw _dataError('The input is too large for the counter length.');
      return _cryptoRun('ctr', { key: raw, param: a.counter, number: a.length, data });
    }
    const number = a.tagLength === undefined ? 128 : a.tagLength;
    if (![32, 64, 96, 104, 112, 120, 128].includes(number)) throw _operation('The tag length is invalid: Must be 32, 64, 96, 104, 112, 120, or 128 bits');
    if (un && data.length < number / 8) throw _operation('The provided data is too small');
    return _cryptoRun(un + 'gcm', { key: raw, param: a.iv, extra: a.additionalData, number, data });
  };
  const _mayUse = (a, key, usage) => {
    if (a.name !== key.algorithm.name) throw _cryptoError('key.algorithm does not match that of operation', 'InvalidAccessError');
    if (!key.usages.includes(usage)) throw _cryptoError('key.usages does not permit this operation', 'InvalidAccessError');
  };
  const _derive = (a, key, length) => {
    if (length === null) throw _operation('No length was specified for the ' + a.name + ' Derive Bits operation.');
    if (length % 8) throw _operation(a.name === 'HKDF' ? 'The length provided for HKDF is not a multiple of 8 bits.' : 'Length for PBKDF2 key derivation must be a multiple of 8 bits.');
    if (a.name === 'HKDF') {
      if (length > 255 * { 'SHA-1': 160, 'SHA-256': 256, 'SHA-384': 384, 'SHA-512': 512 }[a.hash]) throw _operation('The length provided for HKDF is too large.');
      return _cryptoRun('hkdf', { hash: a.hash, key: key.raw, param: a.salt, extra: a.info, length: length / 8 });
    }
    if (!a.iterations) throw _operation('PBKDF2 requires iterations > 0');
    return _cryptoRun('pbkdf2', { hash: a.hash, key: key.raw, param: a.salt, number: a.iterations, length: length / 8 });
  };

  // --- Keys ---
  const _keyUsages = (name) => name === 'HMAC' ? ['sign', 'verify'] : name === 'AES-KW' ? ['wrapKey', 'unwrapKey'] :
    name.startsWith('AES') ? ['encrypt', 'decrypt', 'wrapKey', 'unwrapKey'] : ['deriveKey', 'deriveBits'];
  const _checkUsages = (name, usages) => {
    const may = _keyUsages(name);
    if (!usages.every((u) => may.includes(u))) throw _cryptoError('Cannot create a key using the specified key usages.', 'SyntaxError');
  };
  const _newKey = (algorithm, raw, extractable, usages) => {
    if (!usages.length) throw _cryptoError('Usages cannot be empty when creating a key.', 'SyntaxError');
    return new CryptoKey(_make, { type: 'secret', extractable, algorithm, usages, raw });
  };
  const _aesBits = (length) => {
    if (![128, 192, 256].includes(length)) throw _operation('AES key length must be 128, 192 or 256 bits');
    return length;
  };
  // The bits behind the last one of a key are zero
  const _cutKey = (raw, length) => {
    if (length % 8) raw[raw.length - 1] &= 0xFF00 >> length % 8;
    return raw;
  };
  const _jwkAlgorithm = (a) => a.name === 'HMAC' ? (a.hash.name || a.hash).replace('SHA-', 'HS') : 'A' + a.length + a.name.slice(4);
  const _jwkTexts = ['alg', 'crv', 'd', 'dp', 'dq', 'e', 'k', 'kty', 'n', 'p', 'q', 'qi', 'use', 'x', 'y'];
  // The dictionary JsonWebKey, as far as keys of these kinds have it
  const _webKey = (v, where) => {
    if (!v || (typeof v !== 'object' && typeof v !== 'function')) throw new TypeError(where + "The provided value is not of type 'JsonWebKey'.");
    const out = { __proto__: null };
    for (const name of [..._jwkTexts, 'ext', 'key_ops'].sort()) {
      const value = v[name];
      if (value !== undefined) out[name] = name === 'ext' ? !!value : name === 'key_ops' ? _sequence(value, where, 'key_ops') : `${value}`;
    }
    return out;
  };
  const _webKeyBytes = (jwk, a, extractable, usages) => {
    const unlike = (name, more = '') => _dataError('The JWK "' + name + '" member was inconsistent with that specified by the Web Crypto call' + more);
    const usageText = '. The JWK usage must be a superset of those requested';
    for (const name of ['kty', 'k']) {
      if (jwk[name] === undefined) throw _dataError('The required JWK member "' + name + '" was missing');
      if (name === 'kty' && jwk.kty !== 'oct') throw _dataError('The JWK "kty" member was not "oct"');
    }
    if (!/^[\w-]*$/.test(jwk.k) || jwk.k.length % 4 === 1) throw _dataError('The JWK member "k" could not be base64url decoded or contained padding');
    const raw = _fromBase64Url(jwk.k);
    if (jwk.ext === false && extractable) throw _dataError('The "ext" member of the JWK dictionary is inconsistent what that specified by the Web Crypto call');
    if (jwk.use !== undefined && jwk.use !== (a.name === 'HMAC' ? 'sig' : 'enc')) throw unlike('use', usageText);
    if (jwk.key_ops) {
      if (new Set(jwk.key_ops).size !== jwk.key_ops.length) throw _dataError('The "key_ops" member of the JWK dictionary contains duplicate usages.');
      if (!usages.every((u) => jwk.key_ops.includes(u))) throw unlike('key_ops', usageText);
    }
    if (jwk.alg !== undefined) {
      const length = a.name === 'HMAC' ? 0 : [128, 192, 256].find((n) => jwk.alg === _jwkAlgorithm({ name: a.name, length: n }));
      if (length === undefined || (!length && jwk.alg !== _jwkAlgorithm(a))) throw unlike('alg');
      if (length && length !== raw.length * 8) throw _dataError('The JWK "k" member did not include the right length of key data for the given algorithm.');
    }
    return raw;
  };
  const _base64Url = 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_';
  const _toBase64Url = (bytes) => {
    let out = '', bits = 0, n = 0;
    for (const b of bytes) for (bits = bits << 8 | b, n += 8; n >= 6;) out += _base64Url[bits >> (n -= 6) & 63];
    return n ? out + _base64Url[bits << 6 - n & 63] : out;
  };
  const _fromBase64Url = (text) => {
    const out = new Uint8Array(text.length * 6 >> 3);
    let bits = 0, n = 0, at = 0;
    for (const c of text) {
      bits = bits << 6 | _base64Url.indexOf(c);
      if ((n += 6) >= 8) out[at++] = bits >> (n -= 8);
    }
    return out;
  };
  // `data` are bytes, or a JsonWebKey as _webKey() gives it
  const _import = (format, data, a, extractable, usages) => {
    const derives = a.name === 'HKDF' || a.name === 'PBKDF2';
    if (format !== 'raw' && (format !== 'jwk' || derives)) throw _cryptoError('Unsupported import key format for algorithm', 'NotSupportedError');
    _checkUsages(a.name, usages);
    if (derives) {
      if (extractable) throw _cryptoError('KDF keys must set extractable=false', 'SyntaxError');
      return _newKey({ name: a.name }, data, false, usages);
    }
    const raw = format === 'jwk' ? _webKeyBytes(data, a, extractable, usages) : data, bits = raw.length * 8;
    if (a.name !== 'HMAC') {
      if (![128, 192, 256].includes(bits)) throw _dataError('AES key data must be 128, 192 or 256 bits');
      return _newKey({ name: a.name, length: bits }, raw, extractable, usages);
    }
    if (!bits) throw _dataError('HMAC key data must not be empty');
    const length = a.length === undefined ? bits : a.length;
    if (length > bits || length <= bits - 8) throw _dataError('The optional HMAC key length must be shorter than the key data, and by no more than 7 bits.');
    return _newKey({ name: 'HMAC', hash: { name: a.hash }, length }, _cutKey(raw, length), extractable, usages);
  };
  // The bytes of a key, or its JsonWebKey
  const _export = (format, key) => {
    if (format !== 'raw' && format !== 'jwk') throw _cryptoError('Unsupported export key format for algorithm', 'NotSupportedError');
    return format === 'raw' ? _copyBytes(key.raw) :
      { alg: _jwkAlgorithm(key.algorithm), ext: key.extractable, k: _toBase64Url(key.raw), key_ops: [...key.usages], kty: 'oct' };
  };
  const _hmacBits = (a) => {
    if (a.length === 0) throw _operation('HMAC key length must not be zero');
    return a.length === undefined ? _blockBits[a.hash] : a.length;
  };
  // Wrapping is encryption for those that have no own way
  const _wrapAlgorithm = (op, other, given, where) => {
    const name = _cryptoNames.get(_asciiLower(`${given && typeof given === 'object' ? given.name : given}`));
    return _normalize(name && _cryptoAlgorithms[name][op] ? op : name && _cryptoAlgorithms[name][other] ? other : op, given, where);
  };

  // Each takes what its error messages begin with, and then the arguments of the page
  const _subtleMethods = {
    digest: [2, async (where, algorithm, data) => {
      data = _bytesArgument(data, where, 2);
      return _cryptoRun('digest', { hash: _normalize('digest', algorithm, where).name, data });
    }],
    generateKey: [3, async (where, algorithm, extractable, usages) => {
      usages = _usagesArgument(usages, where);
      const a = _normalize('generateKey', algorithm, where);
      _checkUsages(a.name, usages);
      const length = a.name === 'HMAC' ? _hmacBits(a) : _aesBits(a.length), raw = new Uint8Array(Math.ceil(length / 8));
      for (let at = 0; at < raw.length; at += 65536) _H.__brwsr_crypto_random(raw.subarray(at, at + 65536));
      return _newKey(a.name === 'HMAC' ? { name: a.name, hash: { name: a.hash }, length } : { name: a.name, length }, _cutKey(raw, length), !!extractable, usages);
    }],
    importKey: [5, async (where, format, data, algorithm, extractable, usages) => {
      format = _formatArgument(format, where);
      const bytes = _sourceBytes(data);
      if (!bytes === (format !== 'jwk')) throw new TypeError(where + (bytes ? 'Key data must be an object for JWK import' : 'Key data must be a BufferSource for non-JWK formats'));
      usages = _usagesArgument(usages, where);
      data = bytes || _webKey(data, where);
      return _import(format, data, _normalize('importKey', algorithm, where), !!extractable, usages);
    }],
    exportKey: [2, async (where, format, key) => {
      format = _formatArgument(format, where);
      key = _keyArgument(key, where, 2);
      if (!key.extractable) throw _cryptoError(where + 'key is not extractable', 'InvalidAccessError');
      const out = _export(format, key);
      return format === 'raw' ? out.buffer : out;
    }],
    ...Object.fromEntries(['encrypt', 'decrypt'].map((op) => [op, [3, async (where, algorithm, key, data) => {
      key = _keyArgument(key, where, 2);
      data = _bytesArgument(data, where, 3);
      const a = _normalize(op, algorithm, where);
      _mayUse(a, key, op);
      return _cipher(a, key, op, data);
    }]])),
    sign: [3, async (where, algorithm, key, data) => {
      key = _keyArgument(key, where, 2);
      data = _bytesArgument(data, where, 3);
      _mayUse(_normalize('sign', algorithm, where), key, 'sign');
      return _cryptoRun('hmac', { hash: key.algorithm.hash.name, key: key.raw, data });
    }],
    verify: [4, async (where, algorithm, key, signature, data) => {
      key = _keyArgument(key, where, 2);
      signature = _bytesArgument(signature, where, 3);
      data = _bytesArgument(data, where, 4);
      _mayUse(_normalize('verify', algorithm, where), key, 'verify');
      return new Uint8Array(await _cryptoRun('verify', { hash: key.algorithm.hash.name, key: key.raw, param: signature, data }))[0] === 1;
    }],
    deriveBits: [2, async (where, algorithm, key, length) => {
      key = _keyArgument(key, where, 2);
      length = length === undefined || length === null ? null : length >>> 0;
      const a = _normalize('deriveBits', algorithm, where);
      _mayUse(a, key, 'deriveBits');
      return _derive(a, key, length);
    }],
    deriveKey: [5, async (where, algorithm, key, type, extractable, usages) => {
      key = _keyArgument(key, where, 2);
      usages = _usagesArgument(usages, where);
      const a = _normalize('deriveBits', algorithm, where), made = _normalize('importKey', type, where), wanted = _normalize('keyLength', type, where);
      _mayUse(a, key, 'deriveKey');
      const length = made.name === 'HMAC' ? _hmacBits(wanted) : made.name.startsWith('AES') ? _aesBits(wanted.length) : null;
      return _import('raw', new Uint8Array(await _derive(a, key, length)), made, !!extractable, usages);
    }],
    wrapKey: [4, async (where, format, key, wrapping, algorithm) => {
      format = _formatArgument(format, where);
      key = _keyArgument(key, where, 2);
      wrapping = _keyArgument(wrapping, where, 3);
      const a = _wrapAlgorithm('wrapKey', 'encrypt', algorithm, where);
      _mayUse(a, wrapping, 'wrapKey');
      if (!key.extractable) throw _cryptoError('key is not extractable', 'InvalidAccessError');
      const out = _export(format, key), data = format === 'raw' ? out : _utf8Of(_jsonText(out));
      if (a.name !== 'AES-KW') return _cipher(a, wrapping, 'encrypt', data);
      if (data.length % 8) throw _operation('The AES-KW input data length is invalid: not a multiple of 8 bytes');
      return _cryptoRun('wrap', { key: wrapping.raw, data });
    }],
    unwrapKey: [7, async (where, format, data, wrapping, algorithm, type, extractable, usages) => {
      format = _formatArgument(format, where);
      data = _bytesArgument(data, where, 2);
      wrapping = _keyArgument(wrapping, where, 3);
      usages = _usagesArgument(usages, where);
      const a = _wrapAlgorithm('unwrapKey', 'decrypt', algorithm, where), made = _normalize('importKey', type, where);
      _mayUse(a, wrapping, 'unwrapKey');
      if (a.name === 'AES-KW' && (data.length < 24 || data.length % 8)) throw _operation('The provided data is too small');
      let plain = new Uint8Array(await (a.name === 'AES-KW' ? _cryptoRun('unwrap', { key: wrapping.raw, data }) : _cipher(a, wrapping, 'decrypt', data)));
      if (format === 'jwk') {
        const bad = () => _dataError('JWK input could not be parsed to a JSON dictionary');
        try { plain = _jsonParse(new G.TextDecoder().decode(plain)); } catch { throw bad(); }
        if (!plain || typeof plain !== 'object') throw bad();
        plain = _webKey(plain, where);
      }
      return _import(format, plain, made, !!extractable, usages);
    }],
  };
  const _method = (C, self, name, count, body) => {
    const where = "Failed to execute '" + name + "' on '" + C.name + "': ";
    Object.defineProperty(body, 'name', { value: name, configurable: true });
    Object.defineProperty(body, 'length', { value: count, configurable: true });
    Object.defineProperty(C.prototype, name, { value: body, writable: true, enumerable: true, configurable: true });
    return (given, n) => {
      if (given !== self) throw new TypeError('Illegal invocation');
      if (n < count) throw new TypeError(where + count + ' argument' + (count > 1 ? 's' : '') + ' required, but only ' + n + ' present.');
      return where;
    };
  };
  for (const [name, [count, run]] of Object.entries(_subtleMethods)) {
    const check = _method(SubtleCrypto, _subtle, name, count, { async [name](...given) { return run(check(this, given.length), ...given); } }[name]);
  }

  // --- crypto ---
  const _integerViews = /^(?:Big)?(?:Int|Uint)\d+(?:Clamped)?Array$/;
  const _viewBytes = Object.getOwnPropertyDescriptor(Object.getPrototypeOf(Uint8Array.prototype), 'byteLength').get;
  const _random = _method(Crypto, _crypto, 'getRandomValues', 1, function(array) {
    const where = _random(this, arguments.length);
    if (!_isView(array)) throw new TypeError(where + "parameter 1 is not of type 'ArrayBufferView'.");
    const kind = _viewKind.call(array) || 'DataView';
    if (!_integerViews.test(kind))
      throw _cryptoError(where + "The provided ArrayBufferView is of type '" + kind.replace('Array', '') + "', which is not an integer array type.", 'TypeMismatchError');
    const bytes = _viewBytes.call(array);
    if (bytes > 65536) throw _cryptoError(where + "The ArrayBufferView's byte length (" + bytes + ') exceeds the number of bytes of entropy available via this API (65536).', 'QuotaExceededError');
    _H.__brwsr_crypto_random(array);
    return array;
  });
  W.Crypto = Crypto;
  if (_secure) { // the rest is not there for pages that came over an open line
    const uuid = _method(Crypto, _crypto, 'randomUUID', 0, { randomUUID() { uuid(this, 0); return _H.__brwsr_crypto_uuid(); } }.randomUUID);
    Object.defineProperty(Crypto.prototype, 'subtle', { get() { if (this !== _crypto) throw new TypeError('Illegal invocation'); return _subtle; }, enumerable: true, configurable: true });
    Object.assign(W, { CryptoKey, SubtleCrypto });
  }
  return _crypto;
  };
  const _cryptoInterfaces = {}, _pageCrypto = _cryptoParts(_cryptoInterfaces);
  Object.assign(G, _cryptoInterfaces);
  Object.defineProperty(G, 'crypto', { get() { return _pageCrypto; }, enumerable: true, configurable: true });
)JS"
