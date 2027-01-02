// Interfaces on navigator: storage, userActivation, credentials
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
// Part of kWebApiPrelude in js_engine.cc

R"JS(
  const _secure = G.isSecureContext = _H.__brwsr_secure;
  const _single = (key) => { if (key !== _make) throw new TypeError('Illegal constructor'); };
  const _mustBe = (o, own) => { if (o !== own) throw new TypeError('Illegal invocation'); };
  const _navAttribute = (name, value) => Object.defineProperty(Navigator.prototype, name, { get() { return value; }, enumerable: true, configurable: true });
  // Web IDL: what a script gave as a dictionary
  function _dictionary(value, where, type) {
    if (value === undefined || value === null) return {};
    if (typeof value !== 'object' && typeof value !== 'function') throw new TypeError(where + "The provided value is not of type '" + type + "'.");
    return value;
  }
  function _enumMember(o, key, values, where, type, name) {
    const v = o[key];
    if (v === undefined) return undefined;
    const s = `${v}`;
    if (!values.includes(s)) throw new TypeError(where + "Failed to read the '" + key + "' property from '" + type + "': The provided value '" + s + "' is not a valid enum value of type " + name + '.');
    return s;
  }
  const _fullyActive = () => _H.__brwsr_document_shown(_H.__brwsr_idb_client());

  // --- navigator.storage (Storage 8). Nothing of it is ever removed to make room, but nobody was asked to promise that ---
  class StorageManager {
    constructor() { _single(arguments[0]); }
    async estimate() {
      _mustBe(this, _navStorage);
      const [local, most, file] = _storageSizes('estimate'), cached = _H.__brwsr_cache_bytes ? _H.__brwsr_cache_bytes() : 0; // that is in memory and has no limit
      return { quota: most + cached, usage: local + cached + (file >= 0 ? file : _H.__brwsr_idb_bytes ? _H.__brwsr_idb_bytes() : 0) };
    }
    async persisted() { _mustBe(this, _navStorage); _storageSizes('persisted'); return false; }
    async persist() { _mustBe(this, _navStorage); _storageSizes('persist'); return _permissionStates['persistent-storage'] === 'granted'; }
  }
  function _storageSizes(what) {
    const sizes = _H.__brwsr_storage_sizes(); // of the document that runs
    if (!sizes) throw new TypeError("Failed to execute '" + what + "' on 'StorageManager': this origin has no storage.");
    return sizes;
  }
  const _navStorage = new StorageManager(_make);
  if (_H.__brwsr_worker_port) delete StorageManager.prototype.persist; // [Exposed=Window]
  if (_secure) { G.StorageManager = StorageManager; _navAttribute('storage', _navStorage); }

  // --- navigator.userActivation (HTML 6.4.4), of the window that runs ---
  class UserActivation {
    constructor() { _single(arguments[0]); }
    get hasBeenActive() { _mustBe(this, _navActivation); return _H.__brwsr_user_activation() > 0; }
    get isActive() { _mustBe(this, _navActivation); return _H.__brwsr_user_activation() > 1; }
  }
  const _navActivation = new UserActivation(_make);
  G.UserActivation = UserActivation;
  _navAttribute('userActivation', _navActivation);

  // --- navigator.credentials (Credential Management 2). There are no credential types here: that is the answer to each request ---
  class Credential {
    constructor() { throw new TypeError('Illegal constructor'); }
    get id() { throw new TypeError('Illegal invocation'); }
    get type() { throw new TypeError('Illegal invocation'); }
    static async isConditionalMediationAvailable() { return false; }
  }
  const _mediations = ['silent', 'optional', 'conditional', 'required'];
  function _askCredential(what, type, options) {
    const where = "Failed to execute '" + what + "' on 'CredentialsContainer': ", o = _dictionary(options, where, type);
    _enumMember(o, 'mediation', _mediations, where, type, 'CredentialMediationRequirement');
    const signal = o.signal;
    if (signal !== undefined && !(signal instanceof G.AbortSignal)) throw new TypeError(where + "Failed to read the 'signal' property from '" + type + "': Failed to convert value to 'AbortSignal'.");
    if (!_fullyActive()) throw new G.DOMException('The document is not fully active.', 'InvalidStateError');
    if (signal && signal.aborted) throw signal.reason;
    throw new G.DOMException('The user agent does not support credentials of the types that were asked for.', 'NotSupportedError');
  }
  class CredentialsContainer {
    constructor() { _single(arguments[0]); }
    async get() { _mustBe(this, _navCredentials); _askCredential('get', 'CredentialRequestOptions', arguments[0]); }
    async create() { _mustBe(this, _navCredentials); _askCredential('create', 'CredentialCreationOptions', arguments[0]); }
    async store(credential) {
      _mustBe(this, _navCredentials);
      throw new TypeError("Failed to execute 'store' on 'CredentialsContainer': " + (arguments.length ? "parameter 1 is not of type 'Credential'." : '1 argument required, but only 0 present.'));
    }
    async preventSilentAccess() {
      _mustBe(this, _navCredentials);
      if (!_fullyActive()) throw new G.DOMException('The document is not fully active.', 'InvalidStateError');
    }
  }
  const _navCredentials = new CredentialsContainer(_make);
  if (_secure) { G.Credential = Credential; G.CredentialsContainer = CredentialsContainer; _navAttribute('credentials', _navCredentials); }
)JS"
