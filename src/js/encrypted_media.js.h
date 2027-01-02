// Encrypted Media Extensions without a key system: the interfaces are there, scripts get no objects of them
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
// Part of kWebApiPrelude in js_engine.cc

R"JS(
  _perWindow((W) => {
    // There is no object to call a method on: it throws, one that is 'async' rejects
    const make = (name, Base, getters, methods, handlers) => {
      const fail = () => { throw new TypeError("Failed to construct '" + name + "': Illegal constructor"); };
      const C = Base ? class extends Base { constructor() { fail(); } } : class { constructor() { fail(); } };
      Object.defineProperty(C, 'name', { value: name, configurable: true });
      const foreign = () => { throw new TypeError('Illegal invocation'); };
      for (const key of getters) {
        const get = Object.getOwnPropertyDescriptor({ get [key]() { return foreign(); } }, key).get;
        Object.defineProperty(C.prototype, key, { get, enumerable: true, configurable: true });
      }
      for (const [key, [length, kind]] of Object.entries(methods)) {
        const run = kind ? { async [key]() { foreign(); } }[key] : { [key]() { foreign(); } }[key];
        Object.defineProperty(run, 'length', { value: length, configurable: true });
        Object.defineProperty(C.prototype, key, { value: run, writable: true, enumerable: true, configurable: true });
      }
      if (handlers) _handlers(C, handlers);
      Object.defineProperty(C.prototype, Symbol.toStringTag, { value: name, configurable: true });
      return W[name] = C;
    };
    if (_secure) {
      make('MediaKeySystemAccess', null, ['keySystem'], { getConfiguration: [0], createMediaKeys: [0, 'async'] });
      make('MediaKeys', null, [], { createSession: [0], getStatusForPolicy: [0, 'async'], setServerCertificate: [1, 'async'] });
      make('MediaKeySession', G.EventTarget, ['sessionId', 'expiration', 'closed', 'keyStatuses'],
        { generateRequest: [2, 'async'], load: [1, 'async'], update: [1, 'async'], close: [0, 'async'], remove: [0, 'async'] }, 'keystatuseschange message');
      const Statuses = make('MediaKeyStatusMap', null, ['size'], { has: [1], get: [1], entries: [0], keys: [0], values: [0], forEach: [1] });
      Object.defineProperty(Statuses.prototype, Symbol.iterator, { value: Statuses.prototype.entries, writable: true, configurable: true });
    }
    const buffer = (v) => { if (!_isBuffer(v)) throw new TypeError("The provided value is not of type 'ArrayBuffer'."); return v; };
    const types = ['license-request', 'license-renewal', 'license-release', 'individualization-request'];
    _eventClass('MediaEncryptedEvent', G.Event, { initDataType: ['', String], initData: [null, (v) => v === null ? null : buffer(v)] }, W);
    if (_secure) {
      // Both members are required
      const members = { message: buffer, messageType: (v) => { v = `${v}`; if (!types.includes(v)) throw new TypeError("The provided value '" + v + "' is not a valid enum value of type MediaKeyMessageType."); return v; } };
      const where = "Failed to construct 'MediaKeyMessageEvent': ";
      class MediaKeyMessageEvent extends G.Event {
        constructor(type, init) {
          if (arguments.length < 2) throw new TypeError(where + '2 arguments required, but only ' + arguments.length + ' present.');
          super(type, init);
          for (const k in members) {
            const v = init ? init[k] : undefined;
            if (v === undefined) throw new TypeError(where + "Failed to read the '" + k + "' property from 'MediaKeyMessageEventInit': Required member is undefined.");
            _evSet(this, k, members[k](v));
          }
        }
      }
      for (const k in members) _evRead(MediaKeyMessageEvent, k);
      _evMembers.set(MediaKeyMessageEvent, { ..._evMembers.get(G.Event), ...members });
      _evTag(MediaKeyMessageEvent, 'MediaKeyMessageEvent', W);
    }
  });
  if (_secure) {
    Object.defineProperty(HTMLMediaElement.prototype, 'mediaKeys', { get() { return null; }, enumerable: true, configurable: true });
    Object.defineProperty(HTMLMediaElement.prototype, 'setMediaKeys', { value: { async setMediaKeys(keys) {
      const where = "Failed to execute 'setMediaKeys' on 'HTMLMediaElement': ";
      if (!arguments.length) throw new TypeError(where + '1 argument required, but only 0 present.');
      if (keys !== null && keys !== undefined) throw new TypeError(where + "parameter 1 is not of type 'MediaKeys'.");
    } }.setMediaKeys, writable: true, enumerable: true, configurable: true });
  }
)JS"
