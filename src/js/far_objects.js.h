// The prelude's half of far_objects.h: windows of one origin in different runtimes share their objects through proxies
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
// Part of kWebApiPrelude in js_engine.cc

R"JS(
  // --- Objects of other runtimes (HTML 7.2: windows of one origin can reach each other) ---
  // A value crosses as [kind, ...]: an object by the number it has where it lives, a window by its own number
  const _farSend = _H.__brwsr_far_send, _farReach = _H.__brwsr_far_reach, _realm = _H.__brwsr_realm;
  const FAR_VALUE = 0, FAR_KEY = 1, FAR_KNOWN = 2, FAR_WINDOW = 3, FAR_PLACE = 4, FAR_YOURS = 5, FAR_MINE = 6, FAR_MEMBER = 7, FAR_LIST = 8;
  const _pinned = (map) => { for (const name of ['get', 'set', 'delete', 'has']) map[name] = map[name]; return map; };
  const _farOps = {}; // the functions of Reflect, whatever the page makes of that
  for (const name of Reflect.ownKeys(Reflect)) if (typeof name === 'string') _farOps[name] = Reflect[name];
  const _symbolKey = Symbol.keyFor, _symbolFor = Symbol.for, _farArray = Array.isArray, _FarWeak = G.WeakRef, _FarProxy = Proxy, _bound = Function.prototype.bind;
  const _knownSymbols = _pinned(new Map()); // by name and the reverse
  for (const name of Reflect.ownKeys(Symbol)) if (typeof Symbol[name] === 'symbol') _knownSymbols.set(name, Symbol[name]).set(Symbol[name], name);

  const _lentIds = _pinned(new WeakMap()), _lentSymbols = _pinned(new Map()); // the numbers of own objects and symbols
  let _lastLent = 0;
  const _lent = _pinned(new Map());     // by runtime: what it has of here, by number
  const _borrowed = _pinned(new Map()); // by runtime: what is here of it, by number
  const _farHomes = _pinned(new WeakMap()), _farSymbolHomes = _pinned(new Map()); // of those: { realm, id, type }
  const _farLost = new G.FinalizationRegistry((home) => {
    const held = _borrowed.get(home.realm);
    if (held?.get(home.id)?.home !== home) return; // it came again meanwhile
    held.delete(home.id);
    _farSend(home.realm, ['free', home.id]);
  });
  function _farTable(tables, realm) {
    let table = tables.get(realm);
    if (!table) tables.set(realm, table = _pinned(new Map()));
    return table;
  }
  function _lend(v, realm) {
    const ids = typeof v === 'symbol' ? _lentSymbols : _lentIds;
    let id = ids.get(v);
    if (!id) ids.set(v, id = ++_lastLent);
    _farTable(_lent, realm).set(id, v);
    return id;
  }
  function _farType(v) {
    if (typeof v === 'symbol') return 'symbol';
    if (typeof v !== 'function') return _farArray(v) ? 'array' : 'object';
    return _H.__brwsr_is_constructor(v) ? 'constructor' : 'function';
  }
  function _farWrite(code, v, realm) {
    const symbol = typeof v === 'symbol';
    if (symbol) {
      const key = _symbolKey(v), known = key === undefined ? _knownSymbols.get(v) : undefined;
      if (key !== undefined) return code.push(FAR_KEY, key);
      if (known !== undefined) return code.push(FAR_KNOWN, known);
    } else if (v === null || (typeof v !== 'object' && typeof v !== 'function')) return code.push(FAR_VALUE, v);
    const window = symbol ? undefined : _numberOfWindow(v);
    if (window !== undefined) return code.push(FAR_WINDOW, window);
    const home = (symbol ? _farSymbolHomes : _farHomes).get(v);
    if (!home) code.push(FAR_MINE, _realm, _lend(v, realm), _farType(v), symbol ? v.description : undefined);
    else if (home.place !== undefined) code.push(FAR_PLACE, home.place);
    else if (home.realm === realm) code.push(FAR_YOURS, home.id);
    else {
      _farAsk(home.realm, ['lend', home.id, realm]);
      code.push(FAR_MINE, home.realm, home.id, home.type, symbol ? v.description : undefined);
    }
  }
  function _farWriteList(code, list, realm) {
    code.push(FAR_LIST, list.length);
    for (let i = 0; i < list.length; i++) _farWrite(code, list[i], realm);
  }
  // Which fields a descriptor has counts as well
  const _farFields = ['value', 'get', 'set', 'writable', 'enumerable', 'configurable'];
  function _farWriteMember(code, d, realm) {
    let fields = 0;
    for (let i = 0; i < 6; i++) if (_farFields[i] in d) fields |= 1 << i;
    code.push(FAR_MEMBER, fields);
    for (let i = 0; i < 6; i++) if (fields & 1 << i) _farWrite(code, d[_farFields[i]], realm);
  }
  function _farRead(at) {
    const { code } = at, kind = code[at.i++];
    if (kind === FAR_VALUE) return code[at.i++];
    if (kind === FAR_KEY) return _symbolFor(code[at.i++]);
    if (kind === FAR_KNOWN) return _knownSymbols.get(code[at.i++]);
    if (kind === FAR_WINDOW) return _windowOf(code[at.i++]);
    if (kind === FAR_PLACE) return _windowOf(code[at.i++]).location;
    if (kind === FAR_YOURS) return _farTable(_lent, at.realm).get(code[at.i++]);
    if (kind === FAR_MINE) return _borrow(code[at.i++], code[at.i++], code[at.i++], code[at.i++]);
    const n = code[at.i++];
    if (kind === FAR_LIST) {
      const list = [];
      for (let i = 0; i < n; i++) list[i] = _farRead(at);
      return list;
    }
    const d = {};
    for (let i = 0; i < 6; i++) if (n & 1 << i) d[_farFields[i]] = _farRead(at);
    return d;
  }
  function _farAsk(realm, code) {
    const answer = _farSend(realm, code);
    if (answer === undefined) throw new TypeError('The window of this object shows another document now');
    if (answer === null) throw new RangeError('Maximum call stack size exceeded');
    const at = { code: answer, i: 1, realm };
    if (answer[0]) return _farRead(at);
    throw _farRead(at);
  }
  // What another runtime asks for
  _H.__brwsr_far_serve = function(realm, code) {
    const op = code[0];
    if (op === 'free') return void _lent.get(realm)?.delete(code[1]);
    if (op === 'lend') {
      _farTable(_lent, code[2]).set(code[1], _farTable(_lent, realm).get(code[1]));
      return [true, FAR_VALUE, undefined];
    }
    if (op === 'take') { // what the window of that runtime had before its first document went
      const kept = _farTable(_lent, 0);
      _farTable(_lent, realm).set(code[1], kept.get(code[1]));
      kept.delete(code[1]);
      return [true, FAR_VALUE, undefined];
    }
    const at = { code, i: 1, realm }, out = [true];
    try {
      const args = [];
      while (at.i < code.length) args.push(_farRead(at));
      const v = _farOps[op](...args);
      if (op === 'ownKeys') _farWriteList(out, v, realm);
      else if (op === 'getOwnPropertyDescriptor' && v) _farWriteMember(out, v, realm);
      else _farWrite(out, v, realm);
    } catch (e) {
      out.length = 0;
      out.push(false);
      _farWrite(out, e, realm);
    }
    return out;
  };
  // HTML 7.4.2.3.2: a blank new window keeps its Window object for the first document of the same origin. What others have
  // put there goes along, in rows: event type or empty, name or options, runtime, value or number there, its type
  const FAR_ROW = 5, FAR_PLAIN = 0, FAR_WIN = -1;
  function _farKeep(out, type, name, v) {
    const home = (typeof v === 'object' && v !== null) || typeof v === 'function' ? _farHomes.get(v) : undefined;
    const window = home || v === G ? undefined : _numberOfWindow(v);
    if (window !== undefined) return out.push(type, name, FAR_WIN, window, '');
    if (!home) return (typeof v !== 'object' || v === null) && typeof v !== 'function' && typeof v !== 'symbol' ? out.push(type, name, FAR_PLAIN, v, '') : 0;
    if (home.place !== undefined) return 0;
    _farAsk(home.realm, ['lend', home.id, 0]);
    return out.push(type, name, home.realm, home.id, home.type);
  }
  _H.__brwsr_window_leave = function() {
    const out = [], listeners = _H.__brwsr_window_listeners(), ordered = []; // handlers have their place among the listeners
    for (let i = 0; i < listeners.length; i += 4) ordered.push([listeners[i], listeners[i + 1], listeners[i + 3], listeners[i + 2]]);
    for (const name of Object.getOwnPropertyNames(G)) {
      if (name.startsWith('__')) continue;
      const d = Object.getOwnPropertyDescriptor(G, name), v = d && (name.startsWith('on') && d.get ? G[name] : d.value);
      if (_farHomes.has(v) || (v !== undefined && !_windowMembers.has(name))) ordered.push([(d.get && G.document[_H.__brwsr_hidden + 'window_since_' + name.slice(2)]) || 0, '', name, v]);
    }
    for (const row of ordered.sort((a, b) => a[0] - b[0])) _farKeep(out, row[1], row[2], row[3]);
    return out;
  };
  _H.__brwsr_window_enter = function(rows) {
    for (let i = 0; i < rows.length; i += FAR_ROW) {
      const [type, name, realm, value, kind] = rows.slice(i, i + FAR_ROW);
      let v = value;
      if (realm === FAR_WIN) v = _windowOf(value);
      else if (realm !== FAR_PLAIN) {
        _farAsk(realm, ['take', value]);
        v = _borrow(realm, value, kind);
      }
      if (type) G.addEventListener(type, v, { capture: !!(name & 1), once: !!(name & 2), passive: !!(name & 4) });
      else G[name] = v;
    }
  };
  _H.__brwsr_far_ended = function(realm) {
    _lent.delete(realm);
    _borrowed.delete(realm);
  };

  // The handler of a proxy. Its target has what the proxy must tell truthfully of it: members that are there for good
  class _FarTraps {
    constructor(home) { this.home = home; this.proxy = null; }
    ask(op, ...given) {
      const { realm, id } = this.home, code = [op, FAR_YOURS, id];
      for (let i = 0; i < given.length; i++) _farWrite(code, given[i], realm);
      return _farAsk(realm, code);
    }
    get(_t, key, receiver) { return receiver === this.proxy ? this.ask('get', key) : this.ask('get', key, receiver); }
    set(_t, key, v, receiver) { return receiver === this.proxy ? this.ask('set', key, v) : this.ask('set', key, v, receiver); }
    has(_t, key) { return this.ask('has', key); }
    deleteProperty(_t, key) { return this.ask('deleteProperty', key); }
    ownKeys() { return this.ask('ownKeys'); }
    getPrototypeOf() { return this.ask('getPrototypeOf'); }
    setPrototypeOf(_t, proto) { return this.ask('setPrototypeOf', proto); }
    getOwnPropertyDescriptor(t, key) {
      const d = this.ask('getOwnPropertyDescriptor', key);
      if (d && !d.configurable) _farOps.defineProperty(t, key, d);
      return d;
    }
    defineProperty(t, key, d) {
      const { realm, id } = this.home, code = ['defineProperty', FAR_YOURS, id];
      _farWrite(code, key, realm);
      _farWriteMember(code, d, realm);
      const done = _farAsk(realm, code);
      if (done && !d.configurable) this.getOwnPropertyDescriptor(t, key);
      return done;
    }
    isExtensible(t) {
      const open = this.ask('isExtensible');
      if (!open && _farOps.isExtensible(t)) {
        for (const key of this.ownKeys()) _farOps.defineProperty(t, key, this.ask('getOwnPropertyDescriptor', key));
        _farOps.setPrototypeOf(t, this.getPrototypeOf());
        _farOps.preventExtensions(t);
      }
      return open;
    }
    preventExtensions(t) { return this.ask('preventExtensions') && !this.isExtensible(t); }
    apply(_t, self, args) {
      const { realm, id } = this.home, code = ['apply', FAR_YOURS, id];
      _farWrite(code, self, realm);
      _farWriteList(code, args, realm);
      return _farAsk(realm, code);
    }
    construct(_t, args, made) {
      const { realm, id } = this.home, code = ['construct', FAR_YOURS, id];
      _farWriteList(code, args, realm);
      if (made !== this.proxy) _farWrite(code, made, realm);
      return _farAsk(realm, code);
    }
  }
  _farOps.setPrototypeOf(_FarTraps.prototype, null);
  function _farTarget(type) {
    if (type === 'array') return [];
    if (type === 'object') return {};
    const f = type === 'constructor' ? _farOps.apply(_bound, function() {}, [null]) : () => {}; // both have no prototype
    delete f.length;
    delete f.name;
    return f;
  }
  function _borrow(realm, id, type, name) {
    const table = _farTable(_borrowed, realm), known = table.get(id);
    let v = type === 'symbol' ? known : known?.ref.deref();
    if (v !== undefined) return v;
    const home = { realm, id, type };
    if (type === 'symbol') {
      v = Symbol(name);
      _farSymbolHomes.set(v, home);
      table.set(id, v);
      return v;
    }
    const traps = new _FarTraps(home);
    v = traps.proxy = new _FarProxy(_farTarget(type), traps);
    _farHomes.set(v, home);
    table.set(id, { home, ref: new _FarWeak(v) });
    _farLost.register(v, home);
    return v;
  }
)JS"
