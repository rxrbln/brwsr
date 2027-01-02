// Web Cryptography: crypto, crypto.subtle and CryptoKey, over webcrypto.h
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
// Part of kWebApiPrelude in js_engine.cc

R"JS(
  const _cryptoKeyState = 'own type extractable algorithm usages'.split(' ').map((n) => _hidden + n);
  _perWindow((W, own) => {
  const TypeError = (own || G).TypeError;
  // --- Interfaces ---
  const _noKey = (key) => { if (key !== _make) throw new TypeError('Illegal constructor'); };
  const _usageOrder = ['encrypt', 'decrypt', 'sign', 'verify', 'deriveKey', 'deriveBits', 'wrapKey', 'unwrapKey'];
  class CryptoKey {
    // `own` is what the key is, `algorithm` and `usages` are the copies that a page sees and may change
    constructor(make, own) {
      _noKey(make);
      this._own = own; this._type = own.type; this._extractable = own.extractable;
      const { hash, publicExponent } = own.algorithm;
      this._algorithm = { ...own.algorithm, ...(publicExponent && { publicExponent: new Uint8Array(publicExponent) }), ...(hash && { hash: { ...hash } }) };
      this._usages = [...own.usages];
    }
  }
  _members(CryptoKey, 'type extractable algorithm usages');
  class SubtleCrypto { constructor() { _noKey(arguments[0]); } }
  class Crypto { constructor() { _noKey(arguments[0]); } }
  const _crypto = new Crypto(_make), _subtle = new SubtleCrypto(_make);

  // --- Web IDL ---
  const _jsonParse = JSON.parse, _jsonText = JSON.stringify;
  const _utf8Of = (text) => new Uint8Array(_H.__brwsr_utf8_to_bytes(text)), _copyBytes = (v) => new Uint8Array(_H.__brwsr_crypto_copy_ab(v) || 0);
  const _viewKind = Object.getOwnPropertyDescriptor(Object.getPrototypeOf(Uint8Array.prototype), Symbol.toStringTag).get;
  // A BufferSource as a copy of its bytes, or undefined if `v` is none
  const _sourceBytes = (v, where) => {
    const bytes = _bufferSource(v, 0, where);
    return bytes && _copyBytes(bytes);
  };
  const _cryptoError = (text, name) => new G.DOMException(text, name);
  const _bytesArgument = (v, where, n) => {
    const bytes = _sourceBytes(v, where);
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
    const bytes = _sourceBytes(v, where);
    if (!bytes) throw new TypeError(where + 'Not a BufferSource');
    return bytes;
  };
  const _hashMember = (v, where) => _normalize('digest', v, where).name;
  const _aes = (modes) => ({ generateKey: { length: _short }, importKey: {}, keyLength: { length: _short }, ...modes });
  const _hashed = { hash: _hashMember, '?length': _long };
  const _gcm = { '?additionalData': _bufferMember, iv: _bufferMember, '?tagLength': _octet };
  const _ctr = { counter: _bufferMember, length: _octet }, _cbc = { iv: _bufferMember };
  const _bigIntegerMember = (v, where) => {
    if (!ArrayBuffer.isView(v) || _viewKind.call(v) !== 'Uint8Array') throw new TypeError(where + 'Not a Uint8Array');
    return _sourceBytes(v, where);
  };
  const _curveMember = (v, where) => {
    v = `${v}`;
    if (!_curveSizes[v]) throw _cryptoError(where + 'Unrecognized namedCurve', 'NotSupportedError');
    return v;
  };
  const _keyMember = (v, where) => {
    if (!v || typeof v !== 'object' || !v._own || !v._own.raw) throw new TypeError(where + 'Must be a CryptoKey');
    return v._own;
  };
  const _derived = (params) => ({ importKey: {}, keyLength: {}, deriveBits: { hash: _hashMember, ...params } });
  const _curveSizes = { __proto__: null, 'P-256': 32, 'P-384': 48, 'P-521': 66 }, _curve = { namedCurve: _curveMember };
  const _cryptoAlgorithms = {
    'SHA-1': { digest: {} }, 'SHA-256': { digest: {} }, 'SHA-384': { digest: {} }, 'SHA-512': { digest: {} },
    'AES-CBC': _aes({ encrypt: _cbc, decrypt: _cbc }), 'AES-CTR': _aes({ encrypt: _ctr, decrypt: _ctr }), 'AES-GCM': _aes({ encrypt: _gcm, decrypt: _gcm }),
    'AES-KW': _aes({ wrapKey: {}, unwrapKey: {} }),
    HMAC: { sign: {}, verify: {}, generateKey: _hashed, importKey: _hashed, keyLength: _hashed },
    ...Object.fromEntries(['RSASSA-PKCS1-v1_5', 'RSA-PSS', 'RSA-OAEP'].map((name) => {
      const salt = { saltLength: _long }, label = { '?label': _bufferMember };
      return [name, { generateKey: { hash: _hashMember, modulusLength: _long, publicExponent: _bigIntegerMember }, importKey: { hash: _hashMember },
        ...(name === 'RSA-OAEP' ? { encrypt: label, decrypt: label } : name === 'RSA-PSS' ? { sign: salt, verify: salt } : { sign: {}, verify: {} }) }];
    })),
    ECDSA: { generateKey: _curve, importKey: _curve, sign: { hash: _hashMember }, verify: { hash: _hashMember } },
    ECDH: { generateKey: _curve, importKey: _curve, deriveBits: { public: _keyMember } },
    Ed25519: { generateKey: {}, importKey: {}, sign: {}, verify: {} }, X25519: { generateKey: {}, importKey: {}, deriveBits: { public: _keyMember } },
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
      await _H.__brwsr_job(job);
      result = _H.__brwsr_crypto_take(job);
    }
    if (!result) throw _operation();
    return result;
  };
  // (algorithm, own key, 'encrypt' or 'decrypt', bytes)
  const _cipher = (a, key, op, data) => {
    const un = op === 'decrypt' ? 'un' : '', raw = key.raw;
    if (a.name === 'RSA-OAEP') {
      _mustHaveType(key, un ? 'private' : 'public');
      return _cryptoRun(un + 'oaep', { hash: key.algorithm.hash.name, key: raw, extra: a.label, data });
    }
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
  const _mustHaveType = (key, type) => {
    if (key.type !== type) throw _cryptoError('key.type does not permit this operation', 'InvalidAccessError');
  };
  // ECDH and X25519
  const _agree = async (a, key, length) => {
    _mustHaveType(key, 'private');
    const other = a.public, curve = key.algorithm.namedCurve;
    if (other.type !== 'public') throw _cryptoError("The public parameter for ECDH key derivation is not a public EC key", 'InvalidAccessError');
    if (other.algorithm.name !== a.name) throw _cryptoError('The public parameter for ECDH key derivation must be for ECDH', 'InvalidAccessError');
    if (other.algorithm.namedCurve !== curve) throw _cryptoError('The public parameter for ECDH key derivation is for a different named curve', 'InvalidAccessError');
    const all = curve ? _curveSizes[curve] * 8 : 256;
    if (length === null) length = all;
    if (length > all) throw _operation('Length specified for ECDH key derivation is too large. Maximum allowed is ' + all + ' bits');
    const secret = new Uint8Array(await _cryptoRun(curve ? 'ec-shared ' + curve : 'x-shared', { key: key.raw, param: other.raw }));
    return _cutKey(secret.slice(0, Math.ceil(length / 8)), length).buffer;
  };
  // (operation, algorithm, own key, signature, data)
  const _signature = (op, a, key, param, data) => {
    _mustHaveType(key, a.name === 'HMAC' ? 'secret' : op === 'sign' ? 'private' : 'public');
    const given = { hash: a.hash || (key.algorithm.hash || {}).name, key: key.raw, param, data, length: a.saltLength };
    if (a.name === 'HMAC') return _cryptoRun(op === 'sign' ? 'hmac' : 'verify', given);
    if (a.name === 'Ed25519') return _cryptoRun('ed-' + op, op === 'sign' ? { key: key.raw, data } : given);
    return _cryptoRun(a.name === 'ECDSA' ? 'ec-' + op + ' ' + key.algorithm.namedCurve : (a.name === 'RSA-PSS' ? 'pss-' : 'rsa-') + op, given);
  };
  const _derive = (a, key, length) => {
    if (a.public) return _agree(a, key, length);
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
  // What the public and the private key may be used for
  const _signing = [['verify'], ['sign']], _agreeing = [[], ['deriveKey', 'deriveBits']];
  const _pairUsages = {
    __proto__: null, ECDSA: _signing, Ed25519: _signing, 'RSASSA-PKCS1-v1_5': _signing, 'RSA-PSS': _signing, ECDH: _agreeing, X25519: _agreeing,
    'RSA-OAEP': [['encrypt', 'wrapKey'], ['decrypt', 'unwrapKey']],
  };
  const _keyUsages = (name) => _pairUsages[name] ? _pairUsages[name].flat() : name === 'HMAC' ? ['sign', 'verify'] : name === 'AES-KW' ? ['wrapKey', 'unwrapKey'] :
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
  const _unlike = (name, more = '') => _dataError('The JWK "' + name + '" member was inconsistent with that specified by the Web Crypto call' + more);
  const _webMember = (jwk, name) => {
    if (jwk[name] === undefined) throw _dataError('The required JWK member "' + name + '" was missing');
    return jwk[name];
  };
  const _webBytes = (jwk, name) => {
    const text = _webMember(jwk, name);
    if (!/^[\w-]*$/.test(text) || text.length % 4 === 1) throw _dataError('The JWK member "' + name + '" could not be base64url decoded or contained padding');
    return _fromBase64Url(text);
  };
  const _webKind = (jwk, kind) => {
    if (_webMember(jwk, 'kty') !== kind) throw _dataError('The JWK "kty" member was not "' + kind + '"');
  };
  const _webUse = (jwk, use, extractable, usages) => {
    const usageText = '. The JWK usage must be a superset of those requested';
    if (jwk.ext === false && extractable) throw _dataError('The "ext" member of the JWK dictionary is inconsistent what that specified by the Web Crypto call');
    if (jwk.use !== undefined && jwk.use !== use) throw _unlike('use', usageText);
    if (jwk.key_ops) {
      if (new Set(jwk.key_ops).size !== jwk.key_ops.length) throw _dataError('The "key_ops" member of the JWK dictionary contains duplicate usages.');
      if (!usages.every((u) => jwk.key_ops.includes(u))) throw _unlike('key_ops', usageText);
    }
  };
  const _webKeyBytes = (jwk, a, extractable, usages) => {
    _webKind(jwk, 'oct');
    const raw = _webBytes(jwk, 'k');
    _webUse(jwk, a.name === 'HMAC' ? 'sig' : 'enc', extractable, usages);
    if (jwk.alg !== undefined) {
      const length = a.name === 'HMAC' ? 0 : [128, 192, 256].find((n) => jwk.alg === _jwkAlgorithm({ name: a.name, length: n }));
      if (length === undefined || (!length && jwk.alg !== _jwkAlgorithm(a))) throw _unlike('alg');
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
  // --- Key pairs: `raw` of a key is the secret number or the point, of RSA the RSAPrivateKey or RSAPublicKey in DER ---
  const _der = (tag, ...parts) => {
    let length = 0, size = [];
    for (const p of parts) length += p.length;
    if (length < 128) size = [length];
    else {
      for (let n = length; n; n >>>= 8) size.unshift(n & 255);
      size.unshift(128 | size.length);
    }
    const out = new Uint8Array(1 + size.length + length);
    out[0] = tag;
    out.set(size, 1);
    let at = 1 + size.length;
    for (const p of parts) {
      out.set(p, at);
      at += p.length;
    }
    return out;
  };
  const _badKey = () => _dataError('');
  // Gives the contents of one element after the other
  const _derReader = (bytes) => {
    let at = 0;
    const next = (tag) => {
      if (bytes[at] !== tag || at + 2 > bytes.length) throw _badKey();
      let n = bytes[at + 1];
      at += 2;
      if (n > 127) {
        const count = n & 127, from = at;
        if (!count || count > 3 || at + count > bytes.length) throw _badKey();
        for (n = 0; at < from + count;) n = n << 8 | bytes[at++];
        if (n < 128 || !bytes[from]) throw _badKey();
      }
      if (at + n > bytes.length) throw _badKey();
      return bytes.subarray(at, at += n);
    };
    const reader = { next, peek: () => bytes[at], end: () => { if (at !== bytes.length) throw _badKey(); } };
    reader.has = (tag, want) => {
      const got = next(tag);
      if (got.length !== want.length || want.some((b, i) => b !== got[i])) throw _badKey();
    };
    return reader;
  };
  const _derNumber = (bytes) => {
    let at = 0;
    while (at < bytes.length - 1 && !bytes[at]) ++at;
    return bytes[at] > 127 ? _der(2, [0], bytes.subarray(at)) : _der(2, bytes.subarray(at));
  };
  const _curveIds = { 'P-256': [0x2A, 0x86, 0x48, 0xCE, 0x3D, 3, 1, 7], 'P-384': [0x2B, 0x81, 4, 0, 0x22], 'P-521': [0x2B, 0x81, 4, 0, 0x23] };
  const _isRsa = (name) => name.startsWith('RSA');
  const _keyId = (a) => _isRsa(a.name) ? _der(0x30, _der(6, [0x2A, 0x86, 0x48, 0x86, 0xF7, 0x0D, 1, 1, 1]), _der(5)) :
    a.namedCurve ? _der(0x30, _der(6, [0x2A, 0x86, 0x48, 0xCE, 0x3D, 2, 1]), _der(6, _curveIds[a.namedCurve])) : _der(0x30, _der(6, [0x2B, 0x65, a.name === 'Ed25519' ? 0x70 : 0x6E]));
  const _pointSize = (a) => a.namedCurve ? 1 + 2 * _curveSizes[a.namedCurve] : 32;
  // The public half of a secret; no answer: it is no key
  const _pointOf = (a, secret) => _cryptoRun(a.namedCurve ? 'ec-public ' + a.namedCurve : a.name === 'Ed25519' ? 'ed-public' : 'x-public', { key: secret })
    .then((out) => new Uint8Array(out), () => { throw _badKey(); });
  const _sameBytes = (x, y) => x.length === y.length && x.every((b, i) => b === y[i]);
  const _rsaNames = ['n', 'e', 'd', 'p', 'q', 'dp', 'dq', 'qi'];
  // The numbers of a key without zeros in front
  const _rsaNumbers = (key) => {
    const r = _derReader(_derReader(key.raw).next(0x30));
    if (key.type === 'private') r.next(2);
    return (key.type === 'private' ? _rsaNames : ['n', 'e']).map((name) => {
      const n = r.next(2);
      return n[0] ? n : n.subarray(1);
    });
  };
  // `a` as _normalize() gives it
  const _checkPairUsages = (a, type, usages) => {
    const may = _pairUsages[a.name][type === 'private' ? 1 : 0];
    if (!usages.every((u) => may.includes(u))) throw _cryptoError('Cannot create a key using the specified key usages.', 'SyntaxError');
  };
  const _pairKey = async (a, type, raw, point, extractable, usages) => {
    _checkPairUsages(a, type, usages);
    if (type === 'private' && !usages.length) throw _cryptoError('Usages cannot be empty when creating a key.', 'SyntaxError');
    const algorithm = { name: a.name };
    if (a.namedCurve) algorithm.namedCurve = a.namedCurve;
    if (_isRsa(a.name)) {
      const bits = new Uint8Array(await _cryptoRun(type === 'private' ? 'rsa-check' : 'rsa-bits', { key: raw }).catch(() => { throw _badKey(); }));
      Object.assign(algorithm, { modulusLength: bits[0] << 8 | bits[1], publicExponent: new Uint8Array(_rsaNumbers({ type, raw })[1]), hash: { name: a.hash } });
    }
    return new CryptoKey(_make, { type, extractable, algorithm, usages, raw, point });
  };
  const _pairUse = (a) => _pairUsages[a.name] === _signing ? 'sig' : 'enc';
  const _pairWebAlgorithm = (a) => {
    const bits = _isRsa(a.name) && Number((a.hash.name || a.hash).slice(4));
    return a.name === 'ECDSA' ? { 'P-256': 'ES256', 'P-384': 'ES384', 'P-521': 'ES512' }[a.namedCurve] : a.name === 'RSA-OAEP' ? 'RSA-OAEP' + (bits === 1 ? '' : '-' + bits) :
      bits ? (a.name === 'RSA-PSS' ? 'PS' : 'RS') + bits : a.name === 'Ed25519' ? 'Ed25519' : undefined;
  };
  const _secretKey = async (a, secret, point, extractable, usages) => {
    if (secret.length !== (a.namedCurve ? _curveSizes[a.namedCurve] : 32)) throw _badKey();
    const own = await _pointOf(a, secret);
    if (point && !_sameBytes(own, point)) throw _badKey();
    return _pairKey(a, 'private', secret, own, extractable, usages);
  };
  const _pointKey = async (a, point, extractable, usages) => {
    if (a.namedCurve && point.length === 1 + _curveSizes[a.namedCurve])
      point = new Uint8Array(await _cryptoRun('ec-expand ' + a.namedCurve, { key: point }).catch(() => { throw _badKey(); }));
    if (point.length !== _pointSize(a)) throw _badKey();
    if (a.namedCurve) await _cryptoRun('ec-is-point ' + a.namedCurve, { key: point }).catch(() => { throw _badKey(); });
    return _pairKey(a, 'public', new Uint8Array(point), undefined, extractable, usages);
  };
  const _importWebPair = (jwk, a, extractable, usages) => {
    const rsa = _isRsa(a.name), isSecret = jwk.d !== undefined, known = _pairWebAlgorithm(a);
    _webKind(jwk, rsa ? 'RSA' : a.namedCurve ? 'EC' : 'OKP');
    _webUse(jwk, _pairUse(a), extractable, usages);
    if (jwk.alg !== undefined && known && jwk.alg !== known && !(a.name === 'Ed25519' && jwk.alg === 'EdDSA')) throw _unlike('alg');
    if (rsa) {
      const numbers = (isSecret ? _rsaNames : ['n', 'e']).map((name) => {
        const n = _webBytes(jwk, name);
        if (!n.length || !n[0]) throw _dataError('The JWK "' + name + '" member ' + (n.length ? 'contained a leading zero.' : 'was empty.'));
        return _derNumber(n);
      });
      return _pairKey(a, isSecret ? 'private' : 'public', _der(0x30, ...(isSecret ? [_der(2, [0])] : []), ...numbers), undefined, extractable, usages);
    }
    if (_webMember(jwk, 'crv') !== (a.namedCurve || a.name)) throw _unlike('crv');
    const sized = (name) => {
      const n = _webBytes(jwk, name), want = a.namedCurve ? _curveSizes[a.namedCurve] : 32;
      if (n.length !== want) throw _dataError('The JWK\'s "' + name + '" member defines an octet string of length ' + n.length + ' bytes but should be ' + want);
      return n;
    };
    const x = sized('x');
    let point = x;
    if (a.namedCurve) {
      point = new Uint8Array(_pointSize(a));
      point[0] = 4;
      point.set(x, 1);
      point.set(sized('y'), 1 + x.length);
    }
    return isSecret ? _secretKey(a, sized('d'), point, extractable, usages) : _pointKey(a, point, extractable, usages);
  };
  const _importPair = (format, data, a, extractable, usages) => {
    const rsa = _isRsa(a.name);
    if (format === 'jwk') return _importWebPair(data, a, extractable, usages);
    if (format === 'raw') {
      if (rsa) throw _cryptoError('Unsupported import key format for algorithm', 'NotSupportedError');
      return _pointKey(a, data, extractable, usages);
    }
    _checkPairUsages(a, format === 'pkcs8' ? 'private' : 'public', usages); // before the data
    const all = _derReader(data), r = _derReader(all.next(0x30)), id = _derReader(_keyId(a)).next(0x30);
    all.end();
    if (format === 'spki') {
      r.has(0x30, id);
      const key = r.next(3);
      r.end();
      if (key[0] !== 0) throw _badKey();
      const raw = new Uint8Array(key.subarray(1));
      return rsa ? _pairKey(a, 'public', raw, undefined, extractable, usages) : _pointKey(a, raw, extractable, usages);
    }
    r.has(2, [0]);
    r.has(0x30, id);
    const key = r.next(4);
    if (r.peek() === 0xA0) r.next(0xA0); // attributes
    r.end();
    if (rsa) return _pairKey(a, 'private', new Uint8Array(key), undefined, extractable, usages);
    const inner = _derReader(key);
    if (!a.namedCurve) {
      const secret = inner.next(4);
      inner.end();
      return _secretKey(a, new Uint8Array(secret), undefined, extractable, usages);
    }
    const whole = _derReader(inner.next(0x30));
    inner.end();
    whole.has(2, [1]);
    const secret = whole.next(4);
    if (whole.peek() === 0xA0) _derReader(whole.next(0xA0)).has(6, _curveIds[a.namedCurve]);
    const point = whole.peek() === 0xA1 ? _derReader(whole.next(0xA1)).next(3) : null;
    whole.end();
    if (point && point[0] !== 0) throw _badKey();
    return _secretKey(a, new Uint8Array(secret), point && point.subarray(1), extractable, usages);
  };
  const _exportPair = (format, key) => {
    const a = key.algorithm, rsa = _isRsa(a.name), secret = key.type === 'private';
    if (format === 'jwk') {
      const out = { key_ops: [...key.usages], ext: key.extractable, kty: rsa ? 'RSA' : a.namedCurve ? 'EC' : 'OKP' }, alg = a.name !== 'ECDSA' && _pairWebAlgorithm(a);
      if (alg) out.alg = alg;
      if (rsa) _rsaNumbers(key).forEach((n, i) => { out[_rsaNames[i]] = _toBase64Url(n); });
      else {
        const point = secret ? key.point : key.raw, size = a.namedCurve && _curveSizes[a.namedCurve];
        out.crv = a.namedCurve || a.name;
        if (secret) out.d = _toBase64Url(key.raw);
        out.x = _toBase64Url(size ? point.subarray(1, 1 + size) : point);
        if (size) out.y = _toBase64Url(point.subarray(1 + size));
      }
      return Object.fromEntries(Object.keys(out).sort().map((name) => [name, out[name]]));
    }
    if ((format === 'raw' && rsa)) throw _cryptoError('Unsupported export key format for algorithm', 'NotSupportedError');
    if (secret !== (format === 'pkcs8')) throw _cryptoError('Key is not of the expected type', 'InvalidAccessError');
    if (format === 'raw') return _copyBytes(key.raw);
    if (format === 'spki') return _der(0x30, _keyId(a), _der(3, [0], key.raw));
    return _der(0x30, _der(2, [0]), _keyId(a), _der(4, rsa ? key.raw : a.namedCurve ? _der(0x30, _der(2, [1]), _der(4, key.raw), _der(0xA1, _der(3, [0], key.point))) : _der(4, key.raw)));
  };
  const _generatePair = async (a, extractable, usages) => {
    const may = _pairUsages[a.name], [open, secret] = may.map((part) => usages.filter((u) => part.includes(u)));
    if (!secret.length) throw _cryptoError('Usages cannot be empty when creating a key.', 'SyntaxError');
    let privateKey, raw;
    if (_isRsa(a.name)) {
      const e = a.publicExponent.reduce((n, b) => n * 256 + b, 0);
      if (e !== 3 && e !== 65537) throw _operation();
      if (a.modulusLength < 256 || a.modulusLength > 16384 || a.modulusLength % 8) throw _operation();
      raw = new Uint8Array(await _cryptoRun('rsa-generate', { number: a.modulusLength, length: e }));
      privateKey = await _pairKey(a, 'private', raw, undefined, extractable, secret);
      raw = _der(0x30, ..._rsaNumbers(privateKey._own).slice(0, 2).map(_derNumber));
    } else {
      if (a.namedCurve) raw = new Uint8Array(await _cryptoRun('ec-generate ' + a.namedCurve, {}));
      else _H.__brwsr_crypto_random(raw = new Uint8Array(32));
      privateKey = await _secretKey(a, raw, undefined, extractable, secret);
      raw = privateKey._own.point;
    }
    return { publicKey: await _pairKey(a, 'public', raw, undefined, true, open), privateKey };
  };
  // `data` are bytes, or a JsonWebKey as _webKey() gives it
  const _import = (format, data, a, extractable, usages) => {
    if (_pairUsages[a.name]) return _importPair(format, data, a, extractable, usages);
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
    if (key.type !== 'secret') return _exportPair(format, key);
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
      if (_pairUsages[a.name]) return _generatePair(a, !!extractable, usages);
      const length = a.name === 'HMAC' ? _hmacBits(a) : _aesBits(a.length), raw = new Uint8Array(Math.ceil(length / 8));
      for (let at = 0; at < raw.length; at += 65536) _H.__brwsr_crypto_random(raw.subarray(at, at + 65536));
      return _newKey(a.name === 'HMAC' ? { name: a.name, hash: { name: a.hash }, length } : { name: a.name, length }, _cutKey(raw, length), !!extractable, usages);
    }],
    importKey: [5, async (where, format, data, algorithm, extractable, usages) => {
      format = _formatArgument(format, where);
      const bytes = _sourceBytes(data, where);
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
      return format === 'jwk' ? out : out.buffer;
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
      const a = _normalize('sign', algorithm, where);
      _mayUse(a, key, 'sign');
      return _signature('sign', a, key, undefined, data);
    }],
    verify: [4, async (where, algorithm, key, signature, data) => {
      key = _keyArgument(key, where, 2);
      signature = _bytesArgument(signature, where, 3);
      data = _bytesArgument(data, where, 4);
      const a = _normalize('verify', algorithm, where);
      _mayUse(a, key, 'verify');
      return new Uint8Array(await _signature('verify', a, key, signature, data))[0] === 1;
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
      const out = _export(format, key), data = format === 'jwk' ? _utf8Of(_jsonText(out)) : out;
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
    _bufferArgument(array, where, 1, 'ArrayBufferView');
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
  W.crypto = _crypto;
  }, { CryptoKey: _cryptoKeyState });
)JS"
