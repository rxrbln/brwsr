// IndexedDB (Indexed Database 3): the objects that scripts see. Keys and values are buffers here, see indexed_db_hooks.h
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
//
// Part of the prelude, a string literal of js_engine.cc: the only text here besides comments of C++.
R"JS(
(function(G, _H) {
  const _own = _H.__brwsr_own_event, _hidden = _H.__brwsr_hidden, _members = _H.__brwsr_members, _handlers = _H.__brwsr_handlers;
  const _microtask = _H.__brwsr_sys.queueMicrotask;
  const { __brwsr_idb_key: _key, __brwsr_idb_key_value: _keyValue, __brwsr_idb_cmp: _cmp, __brwsr_idb_prepare: _prepare, __brwsr_idb_put: _put, __brwsr_idb_seek: _seek,
    __brwsr_idb_in: _in, __brwsr_idb_document: _document } = _H;
  const _secret = {};
  const _err = (name, text) => new G.DOMException(text, name);
  const _class = (C, secret) => { if (secret !== _secret) throw new TypeError("Failed to construct '" + C + "': Illegal constructor"); };
  const _need = (n, has, what) => { if (has < n) throw new TypeError(what + ': ' + n + (n > 1 ? ' arguments' : ' argument') + ' required, but only ' + has + ' present.'); };
  const _enum = (v, otherwise, names, type, what) => {
    if (v === undefined) return otherwise;
    const s = String(v);
    if (!names.includes(s)) throw new TypeError(what + ": The provided value '" + s + "' is not a valid enum value of type " + type + '.');
    return s;
  };
  // WebIDL [EnforceRange]
  const _integer = (v, most, type, what) => {
    const n = Math.trunc(Number(v));
    if (!Number.isFinite(n)) throw new TypeError(what + ": Value is not of type '" + type + "'.");
    if (n < 0 || n > most) throw new TypeError(what + ": Value is outside the '" + type + "' value range.");
    return n + 0;
  };
  class DOMStringList {
    constructor() { throw new TypeError("Failed to construct 'DOMStringList': Illegal constructor"); }
    item(index) { _need(1, arguments.length, "Failed to execute 'item' on 'DOMStringList'"); const i = index >>> 0; return i < this.length ? this[i] : null; }
    contains(name) { _need(1, arguments.length, "Failed to execute 'contains' on 'DOMStringList'"); return Array.prototype.includes.call(this, String(name)); }
  }
  DOMStringList.prototype[Symbol.iterator] = Array.prototype[Symbol.iterator];
  Object.defineProperty(DOMStringList.prototype, Symbol.toStringTag, { value: 'DOMStringList', configurable: true });
  G.DOMStringList = DOMStringList;
  const _names = (list) => { // sorted by units of UTF-16
    const names = Array.from(new Set(list)).sort();
    return Object.defineProperty(Object.assign(Object.create(G.DOMStringList.prototype), names), 'length', { value: names.length });
  };
  _H.__brwsr_event_class('IDBVersionChangeEvent', { oldVersion: [0, (v) => _integer(v, Number.MAX_SAFE_INTEGER, 'unsigned long long', "Failed to construct 'IDBVersionChangeEvent'")],
    newVersion: [null, (v) => v === null ? null : _integer(v, Number.MAX_SAFE_INTEGER, 'unsigned long long', "Failed to construct 'IDBVersionChangeEvent'")] });
  _H.__brwsr_idb_blob_part = (v, name) => v instanceof G.Blob && (name === 'size' || name === 'type' || v instanceof G.File) ? v[name] : undefined;

  // --- Keys, ranges and key paths ---

  function _toKey(v, what) {
    const key = _key(v);
    if (key === 1) throw _err('DataError', what + ': The parameter is not a valid key.');
    if (key === 2) throw _err('DataError', what + ': The viewed ArrayBuffer is detached.');
    return key;
  }
  class IDBKeyRange {
    constructor(secret = undefined, lower, upper, flags) {
      _class('IDBKeyRange', secret);
      this._lowerKey = lower; this._upperKey = upper; this._flags = flags;
      this._lower = lower && _keyValue(lower);
      this._upper = upper === lower ? this._lower : upper && _keyValue(upper);
    }
    get lowerOpen() { return (this._flags & 1) !== 0; }
    get upperOpen() { return (this._flags & 2) !== 0; }
    static only(value) {
      const what = "Failed to execute 'only' on 'IDBKeyRange'";
      _need(1, arguments.length, what);
      const key = _toKey(value, what);
      return new IDBKeyRange(_secret, key, key, 0);
    }
    static lowerBound(lower, open) {
      const what = "Failed to execute 'lowerBound' on 'IDBKeyRange'";
      _need(1, arguments.length, what);
      return new IDBKeyRange(_secret, _toKey(lower, what), undefined, open ? 3 : 2);
    }
    static upperBound(upper, open) {
      const what = "Failed to execute 'upperBound' on 'IDBKeyRange'";
      _need(1, arguments.length, what);
      return new IDBKeyRange(_secret, undefined, _toKey(upper, what), open ? 3 : 1);
    }
    static bound(lower, upper, lowerOpen, upperOpen) {
      const what = "Failed to execute 'bound' on 'IDBKeyRange'";
      _need(2, arguments.length, what);
      const from = _toKey(lower, what), to = _toKey(upper, what), order = _cmp(from, to);
      if (order > 0) throw _err('DataError', what + ': The lower key is greater than the upper key.');
      if (!order && (lowerOpen || upperOpen)) throw _err('DataError', what + ': The lower key and upper key are equal and one of the bounds is open.');
      return new IDBKeyRange(_secret, from, to, (lowerOpen ? 1 : 0) | (upperOpen ? 2 : 0));
    }
    includes(value) {
      const what = "Failed to execute 'includes' on 'IDBKeyRange'";
      _need(1, arguments.length, what);
      const key = _toKey(value, what);
      if (this._lowerKey) { const c = _cmp(key, this._lowerKey); if (c < 0 || (!c && this._flags & 1)) return false; }
      if (this._upperKey) { const c = _cmp(key, this._upperKey); if (c > 0 || (!c && this._flags & 2)) return false; }
      return true;
    }
  }
  _members(IDBKeyRange, 'lower upper');
  // [lower, upper, flags]; all: no query means every key
  function _toRange(query, all, what) {
    if (query === undefined || query === null) {
      if (!all) throw _err('DataError', what + ': No key or key range specified.');
      return [undefined, undefined, 0];
    }
    if (typeof query === 'object' && query._flags !== undefined) return [query._lowerKey, query._upperKey, query._flags];
    const key = _toKey(query, what);
    return [key, key, 0];
  }
  const _identifier = /^[\p{ID_Start}$_][\p{ID_Continue}$\u200c\u200d]*$/u;
  const _validPath = (path) => path === '' || path.split('.').every(part => _identifier.test(part));
  const _isList = (v) => typeof v === 'object' && v !== null && typeof v[Symbol.iterator] === 'function';
  const _toPath = (v) => _isList(v) ? Array.from(v, String) : String(v);
  const _copyOf = (path) => Array.isArray(path) ? path.slice() : path;
  const _checkPath = (path) => Array.isArray(path) ? path.length > 0 && path.every(_validPath) : _validPath(path);

  // --- Tasks: each tells one event, and the store calls for the next one while there are any ---

  const _tasks = [];
  const _for = (document, run) => _H.__brwsr_document_shown(document) ? _in(document, run) : undefined; // nobody is told when it is gone
  function _task(document, run) {
    if (!_tasks.length) _H.__brwsr_idb_ready(true);
    _tasks.push([document, run]);
  }
  // [event, what to do after it (with whether a listener threw, and whether the event was prevented), target, its parents], or nothing
  _H.__brwsr_idb_next = () => {
    const [document, run] = _tasks.shift();
    if (!_tasks.length) _H.__brwsr_idb_ready(false);
    return _for(document, run);
  };
  const _areas = new Map(); // by number: what is open there
  function _area(what) {
    const n = _H.__brwsr_idb_area(); // of the document that runs
    if (n === undefined) throw _err('SecurityError', what + ': access to the Indexed Database API is denied in this context.');
    let area = _areas.get(n);
    if (!area) _areas.set(n, area = { n, requests: new Map(), transactions: new Map(), connections: new Map() });
    return area;
  }
  // A transaction is active until the task that made it is over, and its microtasks
  let _fresh = [];
  function _endFresh() {
    if (!_H.__brwsr_idb_last_microtask()) { _microtask(_endFresh); return; }
    for (const tx of _fresh.splice(0)) { tx._active = false; _settle(tx); }
  }

  // --- Requests ---

  class IDBRequest extends G.EventTarget {
    constructor(secret = undefined, source, tx) {
      _class(new.target.name, secret);
      super();
      this._source = source; this._transaction = tx; this._done = false;
      this._result = undefined; this._error = null;
    }
    get result() {
      if (!this._done) throw _err('InvalidStateError', "Failed to read the 'result' property from 'IDBRequest': The request has not finished.");
      return this._result;
    }
    get error() {
      if (!this._done) throw _err('InvalidStateError', "Failed to read the 'error' property from 'IDBRequest': The request has not finished.");
      return this._error;
    }
    get readyState() { return this._done ? 'done' : 'pending'; }
  }
  _members(IDBRequest, 'source transaction');
  _handlers(IDBRequest, 'success error');
  class IDBOpenDBRequest extends IDBRequest {
    constructor(secret = undefined) { super(secret, null, null); }
  }
  _handlers(IDBOpenDBRequest, 'blocked upgradeneeded');
  function _answer(req, result, error) { req._done = true; req._result = result; req._error = error; }
  const _errorEvent = () => _own('Event', 'error', { bubbles: true, cancelable: true });
  const _nothing = () => {};
  function _refuse(req, error) { _answer(req, undefined, error); return [_errorEvent(), _nothing, req]; }
  const _versionEvent = (type, oldVersion, newVersion) => _own('IDBVersionChangeEvent', type, { oldVersion, newVersion: newVersion || null });

  // --- Transactions ---

  class IDBTransaction extends G.EventTarget {
    constructor(secret = undefined, db, mode, scope, durability) {
      _class('IDBTransaction', secret);
      super();
      this._db = db; this._mode = mode; this._scope = scope; this._durability = durability;
      this._error = null;
      this._document = db._document;
      this._state = 'live';      // or 'committing' after commit(), 'finished'
      this._active = false; this._started = false; this._busy = false; this._queued = false;
      this._queue = [];          // [request or null, function that does it]
      this._stores = new Map();  // of store definitions: their objects
      this._undo = [];           // of what an upgrade does to the definitions
      this._handle = 0;
    }
    get objectStoreNames() { return _names((this._scope || this._db._stores).map(s => s.name)); }
    objectStore(name) {
      const what = "Failed to execute 'objectStore' on 'IDBTransaction'";
      _need(1, arguments.length, what);
      const s = String(name);
      if (this._state !== 'live') throw _err('InvalidStateError', what + ': The transaction has finished.');
      const def = (this._scope || this._db._stores).find(d => d.name === s);
      if (!def) throw _err('NotFoundError', what + ': The specified object store was not found.');
      return _storeOf(this, def);
    }
    commit() {
      const what = "Failed to execute 'commit' on 'IDBTransaction'";
      if (this._state !== 'live') throw _err('InvalidStateError', what + ': The transaction has finished.');
      if (!this._active) throw _err('InvalidStateError', what + ': The transaction is not active.');
      this._state = 'committing';
      this._active = false;
      _settle(this);
    }
    abort() {
      if (this._state !== 'live') throw _err('InvalidStateError', "Failed to execute 'abort' on 'IDBTransaction': The transaction has finished.");
      _abort(this, null);
    }
  }
  _members(IDBTransaction, 'mode durability db error');
  _handlers(IDBTransaction, 'abort complete error');
  function _storeOf(tx, def) {
    let store = tx._stores.get(def);
    if (!store) tx._stores.set(def, store = new IDBObjectStore(_secret, tx, def));
    return store;
  }
  function _mustBeActive(tx, what) {
    if (tx._state !== 'live') throw _err('TransactionInactiveError', what + ': The transaction has finished.');
    if (!tx._active) throw _err('TransactionInactiveError', what + ': The transaction is not active.');
  }
  function _mustWrite(tx, what) {
    _mustBeActive(tx, what);
    if (tx._mode === 'readonly') throw _err('ReadOnlyError', what + ': The transaction is read-only.');
  }
  function _request(tx, source, run, again) {
    const req = again || new IDBRequest(_secret, source, tx);
    tx._queue.push([req, run]);
    _wake(tx);
    return req;
  }
  // A change of stores or indexes, in its place among the requests
  function _change(tx, undo, run) {
    tx._undo.push(undo);
    tx._queue.push([null, run]);
    _wake(tx);
  }
  function _wake(tx) {
    if (!tx._started || tx._busy || tx._queued || !tx._queue.length) return;
    tx._queued = true;
    _task(tx._document, () => _step(tx));
  }
  const _failures = [, () => ['ConstraintError', 'Key already exists in the object store.'], , () => ['ConstraintError', 'Maximum key generator value reached.'],
    () => ['UnknownError', 'The database has been changed by another process.'], () => ['QuotaExceededError', 'The quota has been exceeded.'],
    () => ['UnknownError', 'The database could not be read or written.']];
  function _failure(tx, code) { // a number below 0 is that of an index
    if (code >= 0) return _err(..._failures[code]());
    for (const s of tx._db._stores) for (const i of s.indexes)
      if (i.id === -code) return _err('ConstraintError', "Unable to add key to index '" + i.name + "': at least one key does not satisfy the uniqueness requirements.");
    return _err('ConstraintError', 'At least one key does not satisfy the uniqueness requirements.');
  }
  function _step(tx) {
    tx._queued = false;
    while (tx._queue.length && tx._state !== 'finished') {
      const [req, run] = tx._queue.shift();
      let got, error = null;
      try { got = run(); } catch (e) { error = e; }
      if (typeof got === 'number' && got) error = _failure(tx, got);
      if (!req) {
        if (!error) continue;
        _abort(tx, error);
        return;
      }
      _answer(req, error || !got ? undefined : got[0], error);
      tx._busy = true;
      tx._active = tx._state === 'live';
      return [error ? _errorEvent() : _own('Event', 'success'), (threw, prevented) => {
        tx._busy = tx._active = false;
        if (tx._state === 'finished') return;
        if (threw) _abort(tx, _err('AbortError', 'Uncaught exception in event handler.'));
        else if (error && !prevented) _abort(tx, error);
        else { _wake(tx); _settle(tx); }
      }, req, tx, tx._db];
    }
    _settle(tx);
  }
  // Commits a transaction that nothing can be asked any more
  function _settle(tx) {
    if (!tx._started || tx._busy || tx._queue.length || tx._state === 'finished' || (tx._state === 'live' && tx._active)) return;
    const code = _H.__brwsr_idb_commit(tx._db._area.n, tx._handle);
    if (code) { _abort(tx, _failure(tx, code)); return; }
    _finish(tx);
    _task(tx._document, () => [_own('Event', 'complete'), () => {
      _opened(tx, (req) => tx._db._closed ? _refuse(req, _err('AbortError', 'The connection was closed.')) : [_own('Event', 'success'), _nothing, req]);
    }, tx, tx._db]);
  }
  // The last event of the request that opened the database, after those of its upgrade
  function _opened(tx, run) {
    const req = tx._opening;
    if (!req) return;
    req._transaction = null;
    _task(tx._document, () => { _H.__brwsr_idb_answered(tx._db._area.n, tx._handle); return run(req); });
  }
  function _finish(tx) {
    tx._state = 'finished';
    tx._active = false;
    tx._db._area.transactions.delete(tx._handle);
    if (tx._db._upgrade === tx) tx._db._upgrade = null;
  }
  function _abort(tx, error) {
    if (tx._state === 'finished') return;
    const db = tx._db, open = tx._queue;
    _finish(tx);
    tx._error = error;
    tx._queue = [];
    while (tx._undo.length) tx._undo.pop()();
    _H.__brwsr_idb_abort(db._area.n, tx._handle);
    for (const [req] of open) {
      if (!req) continue;
      _task(tx._document, () => {
        _answer(req, undefined, _err('AbortError', 'The transaction was aborted, so the request cannot be fulfilled.'));
        return [_errorEvent(), _nothing, req, tx, db];
      });
    }
    if (tx._opening) _close(db);
    _task(tx._document, () => [_own('Event', 'abort', { bubbles: true }), () => {
      _opened(tx, (req) => _refuse(req, _err('AbortError', 'Version change transaction was aborted in upgradeneeded event handler.')));
    }, tx, db]);
  }

  // --- Databases ---

  const _indexDef = ([id, name, path, unique, multiEntry]) => ({ id, name, path, unique, multiEntry, deleted: false, key: [id, path, multiEntry] });
  class IDBDatabase extends G.EventTarget {
    constructor(secret = undefined, area, connection, document) {
      _class('IDBDatabase', secret);
      super();
      this._area = area; this._connection = connection; this._document = document;
      this._closed = false; this._upgrade = null;
      const [name, version, stores] = _H.__brwsr_idb_schema(area.n, connection) || ['', 0, []];
      this._name = name; this._version = version;
      this._stores = stores.map(([id, name, path, generates, indexes]) => {
        const def = { id, name, path, generates, indexes: indexes.map(_indexDef), deleted: false };
        def.keys = def.indexes.map(i => i.key);
        return def;
      });
      area.connections.set(connection, this);
    }
    get objectStoreNames() { return _names(this._stores.map(s => s.name)); }
    createObjectStore(name, options) {
      const what = "Failed to execute 'createObjectStore' on 'IDBDatabase'";
      _need(1, arguments.length, what);
      const s = String(name), o = options === undefined || options === null ? {} : options;
      const generates = !!o.autoIncrement, given = o.keyPath, path = given === undefined || given === null ? null : _toPath(given);
      const tx = _upgradeOf(this, what);
      if (path !== null && !_checkPath(path)) throw _err('SyntaxError', what + ': The keyPath option is not a valid key path.');
      if (this._stores.some(d => d.name === s)) throw _err('ConstraintError', what + ': An object store with the specified name already exists.');
      if (generates && (path === '' || Array.isArray(path))) throw _err('InvalidAccessError', what + ': The autoIncrement option was set but the keyPath option was empty or an array.');
      const n = this._area.n, def = { id: _H.__brwsr_idb_id(n), name: s, path, generates, indexes: [], keys: [], deleted: false };
      this._stores.push(def);
      _change(tx, () => { def.deleted = true; this._stores.splice(this._stores.indexOf(def), 1); }, () => _H.__brwsr_idb_create_store(n, tx._handle, def.id, s, path, generates));
      return _storeOf(tx, def);
    }
    deleteObjectStore(name) {
      const what = "Failed to execute 'deleteObjectStore' on 'IDBDatabase'";
      _need(1, arguments.length, what);
      const s = String(name), tx = _upgradeOf(this, what), def = this._stores.find(d => d.name === s);
      if (!def) throw _err('NotFoundError', what + ': The specified object store was not found.');
      def.deleted = true;
      this._stores.splice(this._stores.indexOf(def), 1);
      _change(tx, () => { def.deleted = false; this._stores.push(def); }, () => _H.__brwsr_idb_drop(this._area.n, tx._handle, def.id, 0));
    }
    transaction(storeNames, mode, options) {
      const what = "Failed to execute 'transaction' on 'IDBDatabase'";
      _need(1, arguments.length, what);
      const names = _isList(storeNames) ? Array.from(storeNames, String) : [String(storeNames)];
      const kind = _enum(mode, 'readonly', ['readonly', 'readwrite', 'versionchange'], 'IDBTransactionMode', what);
      const durability = _enum(options === undefined || options === null ? undefined : options.durability, 'default', ['default', 'strict', 'relaxed'], 'IDBTransactionDurability', what);
      if (this._upgrade) throw _err('InvalidStateError', what + ': A version change transaction is running.');
      if (this._closed) throw _err('InvalidStateError', what + ': The database connection is closing.');
      const scope = new Set();
      for (const name of names) {
        const def = this._stores.find(d => d.name === name);
        if (!def) throw _err('NotFoundError', what + ': One of the specified object stores was not found.');
        scope.add(def);
      }
      if (!scope.size) throw _err('InvalidAccessError', what + ': The storeNames parameter was empty.');
      if (kind === 'versionchange') throw new TypeError(what + ": The mode provided ('versionchange') is not one of 'readonly' or 'readwrite'.");
      const stores = Array.from(scope), tx = new IDBTransaction(_secret, this, kind, stores, durability);
      tx._active = true;
      tx._handle = _H.__brwsr_idb_begin(this._area.n, this._connection, kind === 'readwrite', stores.map(d => d.id), durability === 'strict');
      this._area.transactions.set(tx._handle, tx);
      if (!_fresh.length) _microtask(_endFresh);
      _fresh.push(tx);
      return tx;
    }
    close() { _close(this); }
  }
  _members(IDBDatabase, 'name version');
  _handlers(IDBDatabase, 'abort close error versionchange');
  function _close(db) {
    if (db._closed) return;
    db._closed = true;
    db._area.connections.delete(db._connection);
    _H.__brwsr_idb_close(db._area.n, db._connection);
  }
  function _upgradeOf(db, what) {
    const tx = db._upgrade;
    if (!tx) throw _err('InvalidStateError', what + ': The database is not running a version change transaction.');
    _mustBeActive(tx, what);
    return tx;
  }

  // --- Stores and indexes ---

  const _mustExist = (def, what, kind) => { if (def.deleted) throw _err('InvalidStateError', what + ': The ' + kind + ' has been deleted.'); };
  function _rename(tx, def, others, name, kind, C, store, index) {
    const what = "Failed to set the 'name' property on '" + C + "'", s = String(name);
    _mustExist(def, what, kind);
    if (tx._mode !== 'versionchange') throw _err('InvalidStateError', what + ': The database is not running a version change transaction.');
    _mustBeActive(tx, what);
    if (def.name === s) return;
    if (others.some(d => d.name === s)) throw _err('ConstraintError', what + ': An ' + kind + ' with the specified name already exists.');
    const old = def.name;
    def.name = s;
    _change(tx, () => { def.name = old; }, () => _H.__brwsr_idb_rename(tx._db._area.n, tx._handle, store, index, s));
  }
  const _count = (v, what) => v === undefined ? 0 : _integer(v, 0xFFFFFFFF, 'unsigned long', what);
  const _directions = ['next', 'nextunique', 'prev', 'prevunique'];
  // What stores and indexes have in common: [transaction, definition of the store, id of the index or 0]
  function _reader(source, what) {
    const index = source._index, def = source._def;
    if (index) _mustExist(index, what, 'index');
    _mustExist(def, what, index ? 'object store' : 'object store');
    _mustBeActive(source._tx, what);
    return [source._tx, def, index ? index.id : 0];
  }
  function _first(source, query, part, what) {
    const [tx, def, index] = _reader(source, what), range = _toRange(query, false, what);
    return _request(tx, source, () => {
      const got = _seek(tx._db._area.n, tx._handle, def.id, index, ...range, 0, part === 3);
      return typeof got === 'number' ? got : [got[part]];
    });
  }
  function _all(source, query, count, values, what) {
    const most = _count(count, what), [tx, def, index] = _reader(source, what), range = _toRange(query, true, what);
    return _request(tx, source, () => _H.__brwsr_idb_all(tx._db._area.n, tx._handle, def.id, index, ...range, most, values));
  }
  function _countOf(source, query, what) {
    const [tx, def, index] = _reader(source, what), range = _toRange(query, true, what);
    return _request(tx, source, () => _H.__brwsr_idb_count(tx._db._area.n, tx._handle, def.id, index, ...range));
  }
  function _openCursor(source, query, direction, values, what) {
    const way = _enum(direction, 'next', _directions, 'IDBCursorDirection', what), [tx] = _reader(source, what), range = _toRange(query, true, what);
    const cursor = new (values ? IDBCursorWithValue : IDBCursor)(_secret, source, way, range, values);
    return cursor._request = _request(tx, source, () => _move(cursor));
  }
  class IDBObjectStore {
    constructor(secret = undefined, tx, def) {
      _class('IDBObjectStore', secret);
      this._tx = tx; this._def = def; this._keyPath = _copyOf(def.path);
      this._indexes = new Map(); // of index definitions: their objects
    }
    get name() { return this._def.name; }
    set name(v) { _rename(this._tx, this._def, this._tx._db._stores, v, 'object store', 'IDBObjectStore', this._def.id, 0); }
    get indexNames() { return _names(this._def.deleted ? [] : this._def.indexes.map(i => i.name)); }
    get transaction() { return this._tx; }
    get autoIncrement() { return this._def.generates; }
    put(value, key) { const what = "Failed to execute 'put' on 'IDBObjectStore'"; _need(1, arguments.length, what); return _save(this, value, key, true, what); }
    add(value, key) { const what = "Failed to execute 'add' on 'IDBObjectStore'"; _need(1, arguments.length, what); return _save(this, value, key, false, what); }
    delete(query) {
      const what = "Failed to execute 'delete' on 'IDBObjectStore'", tx = this._tx, def = this._def;
      _need(1, arguments.length, what);
      _mustExist(def, what, 'object store');
      _mustWrite(tx, what);
      return _erase(tx, this, def, _toRange(query, false, what));
    }
    clear() {
      const what = "Failed to execute 'clear' on 'IDBObjectStore'", tx = this._tx, def = this._def;
      _mustExist(def, what, 'object store');
      _mustWrite(tx, what);
      return _request(tx, this, () => _H.__brwsr_idb_erase(tx._db._area.n, tx._handle, def.id) || [undefined]);
    }
    get(query) { const what = "Failed to execute 'get' on 'IDBObjectStore'"; _need(1, arguments.length, what); return _first(this, query, 3, what); }
    getKey(query) { const what = "Failed to execute 'getKey' on 'IDBObjectStore'"; _need(1, arguments.length, what); return _first(this, query, 2, what); }
    getAll(query, count) { return _all(this, query, count, true, "Failed to execute 'getAll' on 'IDBObjectStore'"); }
    getAllKeys(query, count) { return _all(this, query, count, false, "Failed to execute 'getAllKeys' on 'IDBObjectStore'"); }
    count(query) { return _countOf(this, query, "Failed to execute 'count' on 'IDBObjectStore'"); }
    openCursor(query, direction) { return _openCursor(this, query, direction, true, "Failed to execute 'openCursor' on 'IDBObjectStore'"); }
    openKeyCursor(query, direction) { return _openCursor(this, query, direction, false, "Failed to execute 'openKeyCursor' on 'IDBObjectStore'"); }
    index(name) {
      const what = "Failed to execute 'index' on 'IDBObjectStore'";
      _need(1, arguments.length, what);
      const s = String(name), def = this._def;
      _mustExist(def, what, 'object store');
      if (this._tx._state === 'finished') throw _err('InvalidStateError', what + ': The transaction has finished.');
      const found = def.indexes.find(i => i.name === s);
      if (!found) throw _err('NotFoundError', what + ': The specified index was not found.');
      return _indexOf(this, found);
    }
    createIndex(name, keyPath, options) {
      const what = "Failed to execute 'createIndex' on 'IDBObjectStore'", tx = this._tx, store = this._def;
      _need(2, arguments.length, what);
      const s = String(name), path = _toPath(keyPath), o = options === undefined || options === null ? {} : options, multiEntry = !!o.multiEntry, unique = !!o.unique;
      if (tx._mode !== 'versionchange') throw _err('InvalidStateError', what + ': The database is not running a version change transaction.');
      _mustExist(store, what, 'object store');
      _mustBeActive(tx, what);
      if (store.indexes.some(i => i.name === s)) throw _err('ConstraintError', what + ': An index with the specified name already exists.');
      if (!_checkPath(path)) throw _err('SyntaxError', what + ': The keyPath argument contains an invalid key path.');
      if (Array.isArray(path) && multiEntry) throw _err('InvalidAccessError', what + ': The keyPath argument was an array and the multiEntry option is true.');
      const n = tx._db._area.n, def = _indexDef([_H.__brwsr_idb_id(n), s, path, unique, multiEntry]);
      _setIndexes(store, store.indexes.concat(def));
      _change(tx, () => { def.deleted = true; _setIndexes(store, store.indexes.filter(i => i !== def)); }, () => _H.__brwsr_idb_create_index(n, tx._handle, store.id, def.key, s, unique));
      return _indexOf(this, def);
    }
    deleteIndex(name) {
      const what = "Failed to execute 'deleteIndex' on 'IDBObjectStore'", tx = this._tx, store = this._def;
      _need(1, arguments.length, what);
      const s = String(name);
      if (tx._mode !== 'versionchange') throw _err('InvalidStateError', what + ': The database is not running a version change transaction.');
      _mustExist(store, what, 'object store');
      _mustBeActive(tx, what);
      const def = store.indexes.find(i => i.name === s);
      if (!def) throw _err('NotFoundError', what + ': The specified index was not found.');
      def.deleted = true;
      _setIndexes(store, store.indexes.filter(i => i !== def));
      _change(tx, () => { def.deleted = false; _setIndexes(store, store.indexes.concat(def)); }, () => _H.__brwsr_idb_drop(tx._db._area.n, tx._handle, store.id, def.id));
    }
  }
  _members(IDBObjectStore, 'keyPath');
  function _setIndexes(store, indexes) { // new lists: requests that wait have the old ones
    store.indexes = indexes;
    store.keys = indexes.map(i => i.key);
  }
  function _indexOf(store, def) {
    let index = store._indexes.get(def);
    if (!index) store._indexes.set(def, index = new IDBIndex(_secret, store, def));
    return index;
  }
  const _erase = (tx, source, def, range) => _request(tx, source, () => _H.__brwsr_idb_erase(tx._db._area.n, tx._handle, def.id, ...range) || [undefined]);
  // must: the key that the value must have, as a cursor is there
  function _save(store, value, key, replaces, what, must, source) {
    const tx = store._tx, def = store._def, inline = def.path !== null;
    if (!must) {
      _mustExist(def, what, 'object store');
      _mustWrite(tx, what);
      if (inline && key !== undefined) throw _err('DataError', what + ': The object store uses in-line keys and the key parameter was provided.');
      if (!inline && !def.generates && key === undefined) throw _err('DataError', what + ': The object store uses out-of-line keys and has no key generator and the key parameter was not provided.');
    }
    const given = must ? inline ? undefined : must : key === undefined ? undefined : _toKey(key, what), keys = def.keys;
    _mustBeActive(tx, what); // a getter of the key can have ended it
    let made;
    tx._active = false; // for the getters of the value
    try { made = _prepare(value, given, def.path, def.generates, keys); } finally { tx._active = tx._state === 'live'; }
    _mustBeActive(tx, what);
    if (made === 1) throw _err('DataError', what + ": Evaluating the object store's key path yielded a value that is not a valid key.");
    if (made === 2) throw _err('DataError', what + ": Evaluating the object store's key path did not yield a value.");
    if (made === 3) throw _err('DataError', what + ': A generated key could not be inserted into the value.');
    if (must && inline && _cmp(made, must, 2)) throw _err('DataError', what + ": The effective object store of this cursor uses in-line keys and evaluating the key path of the value parameter results in a different value than the cursor's effective key.");
    return _request(tx, source || store, () => _put(tx._db._area.n, tx._handle, def.id, made, replaces, def.path, keys));
  }
  class IDBIndex {
    constructor(secret = undefined, store, def) {
      _class('IDBIndex', secret);
      this._objectStore = store; this._index = def; this._keyPath = _copyOf(def.path);
      this._tx = store._tx; this._def = store._def;
    }
    get name() { return this._index.name; }
    set name(v) { _rename(this._tx, this._index, this._def.indexes, v, 'index', 'IDBIndex', this._def.id, this._index.id); }
    get multiEntry() { return this._index.multiEntry; }
    get unique() { return this._index.unique; }
    get(query) { const what = "Failed to execute 'get' on 'IDBIndex'"; _need(1, arguments.length, what); return _first(this, query, 3, what); }
    getKey(query) { const what = "Failed to execute 'getKey' on 'IDBIndex'"; _need(1, arguments.length, what); return _first(this, query, 2, what); }
    getAll(query, count) { return _all(this, query, count, true, "Failed to execute 'getAll' on 'IDBIndex'"); }
    getAllKeys(query, count) { return _all(this, query, count, false, "Failed to execute 'getAllKeys' on 'IDBIndex'"); }
    count(query) { return _countOf(this, query, "Failed to execute 'count' on 'IDBIndex'"); }
    openCursor(query, direction) { return _openCursor(this, query, direction, true, "Failed to execute 'openCursor' on 'IDBIndex'"); }
    openKeyCursor(query, direction) { return _openCursor(this, query, direction, false, "Failed to execute 'openKeyCursor' on 'IDBIndex'"); }
  }
  _members(IDBIndex, 'objectStore keyPath');

  // --- Cursors ---

  class IDBCursor {
    constructor(secret = undefined, source, direction, range, values) {
      _class(new.target.name, secret);
      this._source = source; this._direction = direction; this._range = range; this._values = values;
      this._position = undefined; this._primary = undefined; // as buffers
      this._there = false;                                   // on a record
      this._key = undefined; this._primaryKey = undefined; this._value = undefined;
    }
    advance(count) {
      const what = "Failed to execute 'advance' on 'IDBCursor'";
      _need(1, arguments.length, what);
      const n = _integer(count, 0xFFFFFFFF, 'unsigned long', what);
      if (!n) throw new TypeError(what + ': A count argument with value 0 (zero) was supplied, must be greater than 0.');
      _cursorReady(this, what);
      _iterate(this, undefined, undefined, n);
    }
    continue(key) {
      const what = "Failed to execute 'continue' on 'IDBCursor'";
      _cursorReady(this, what);
      let to;
      if (key !== undefined) {
        to = _toKey(key, what);
        const c = _cmp(to, this._position);
        if (this._direction.startsWith('next') ? c <= 0 : c >= 0) throw _passed(this, what);
      }
      _iterate(this, to, undefined, 1);
    }
    continuePrimaryKey(key, primaryKey) {
      const what = "Failed to execute 'continuePrimaryKey' on 'IDBCursor'";
      _need(2, arguments.length, what);
      const source = this._source, next = this._direction === 'next';
      _cursorActive(this, what);
      if (!source._index) throw _err('InvalidAccessError', what + ": The cursor's source is not an index.");
      if (!next && this._direction !== 'prev') throw _err('InvalidAccessError', what + ": The cursor's direction is not 'next' or 'prev'.");
      _cursorThere(this, what);
      const to = _toKey(key, what), primary = _toKey(primaryKey, what);
      const c = _cmp(to, this._position) || _cmp(primary, this._position, 1);
      if (next ? c <= 0 : c >= 0) throw _passed(this, what);
      _iterate(this, to, primary, 1);
    }
    update(value) {
      const what = "Failed to execute 'update' on 'IDBCursor'", store = this._source._objectStore || this._source;
      _need(1, arguments.length, what);
      _cursorWrites(this, what);
      return _save(store, value, undefined, true, what, this._primary, this);
    }
    delete() {
      _cursorWrites(this, "Failed to execute 'delete' on 'IDBCursor'");
      return _erase(this._source._tx, this, this._source._def, [this._primary, this._primary, 0]);
    }
  }
  _members(IDBCursor, 'source direction key primaryKey request');
  class IDBCursorWithValue extends IDBCursor {}
  _members(IDBCursorWithValue, 'value');
  const _passed = (cursor, what) => _err('DataError', what + ': The parameter is ' + (cursor._direction.startsWith('next') ? 'less' : 'greater') + " than or equal to this cursor's position.");
  function _cursorActive(cursor, what) {
    _mustBeActive(cursor._source._tx, what);
    if (cursor._source._def.deleted || (cursor._source._index && cursor._source._index.deleted)) throw _err('InvalidStateError', what + ": The cursor's source or effective object store has been deleted.");
  }
  function _cursorThere(cursor, what) {
    if (!cursor._there) throw _err('InvalidStateError', what + ': The cursor is being iterated or has iterated past its end.');
  }
  function _cursorReady(cursor, what) { _cursorActive(cursor, what); _cursorThere(cursor, what); }
  function _cursorWrites(cursor, what) {
    _mustWrite(cursor._source._tx, what);
    _cursorReady(cursor, what);
    if (!cursor._values) throw _err('InvalidStateError', what + ': The cursor is a key cursor.');
  }
  function _iterate(cursor, to, primary, count) {
    const req = cursor._request;
    cursor._there = false;
    req._done = false; req._result = undefined;
    _request(cursor._source._tx, cursor._source, () => _move(cursor, to, primary, count), req);
  }
  function _move(cursor, to, primary, count = 1) {
    const { _source: source, _range: range } = cursor, tx = source._tx;
    const got = _seek(tx._db._area.n, tx._handle, source._def.id, source._index ? source._index.id : 0, ...range, _directions.indexOf(cursor._direction), cursor._values, cursor._position, to, primary, count);
    if (typeof got === 'number') return got;
    if (!got.length) { cursor._key = cursor._primaryKey = cursor._value = undefined; return [null]; }
    [cursor._position, cursor._key, cursor._primaryKey, cursor._value, cursor._primary] = got;
    cursor._there = true;
    return [cursor];
  }

  // --- The factory ---

  class IDBFactory {
    constructor(secret = undefined) { _class('IDBFactory', secret); }
    open(name, version) {
      const what = "Failed to execute 'open' on 'IDBFactory'";
      _need(1, arguments.length, what);
      const s = String(name);
      let wanted = 0;
      if (version !== undefined) {
        wanted = _integer(version, Number.MAX_SAFE_INTEGER, 'unsigned long long', what);
        if (!wanted) throw new TypeError(what + ': The version provided must not be 0.');
      }
      const area = _area(what), req = new IDBOpenDBRequest(_secret);
      req._document = _document(); req._wanted = wanted;
      area.requests.set(_H.__brwsr_idb_open(area.n, s, wanted), req);
      return req;
    }
    deleteDatabase(name) {
      const what = "Failed to execute 'deleteDatabase' on 'IDBFactory'";
      _need(1, arguments.length, what);
      const s = String(name), area = _area(what), req = new IDBOpenDBRequest(_secret);
      req._document = _document();
      area.requests.set(_H.__brwsr_idb_delete(area.n, s), req);
      return req;
    }
    async databases() {
      const area = _area("Failed to execute 'databases' on 'IDBFactory'"), document = _document();
      return await new Promise(resolve => area.requests.set(_H.__brwsr_idb_list(area.n), { _document: document, _listed: resolve }));
    }
    cmp(first, second) {
      const what = "Failed to execute 'cmp' on 'IDBFactory'";
      _need(2, arguments.length, what);
      const a = _toKey(first, what);
      return _cmp(a, _toKey(second, what));
    }
  }
  Object.assign(G, { IDBKeyRange, IDBRequest, IDBOpenDBRequest, IDBObjectStore, IDBIndex, IDBCursor, IDBCursorWithValue, IDBTransaction, IDBDatabase, IDBFactory });
  G.indexedDB = new IDBFactory(_secret);

  // --- What the store tells, by Event::Type ---

  const _ofRequest = (run) => (area, id, ...args) => {
    const req = area.requests.get(id);
    return req && _for(req._document, () => run(area, req, id, ...args));
  };
  const _ended = (area, id) => area.requests.delete(id);
  const _told = [
    _ofRequest((area, req, id, connection) => { // Opened
      _ended(area, id);
      _answer(req, new IDBDatabase(_secret, area, connection, req._document), null);
      return [_own('Event', 'success'), _nothing, req];
    }),
    _ofRequest((area, req, id, version) => { // Older
      _ended(area, id);
      return _refuse(req, _err('VersionError', 'The requested version (' + req._wanted + ') is less than the existing version (' + version + ').'));
    }),
    _ofRequest((area, req, id, connection, handle, oldVersion, newVersion) => { // Upgrade
      _ended(area, id);
      const db = new IDBDatabase(_secret, area, connection, req._document), tx = new IDBTransaction(_secret, db, 'versionchange', null, 'default');
      db._upgrade = tx;
      tx._handle = handle; tx._opening = req; tx._started = tx._busy = tx._active = true;
      tx._undo.push(() => { db._version = oldVersion; });
      area.transactions.set(handle, tx);
      _answer(req, db, null);
      req._transaction = tx;
      return [_versionEvent('upgradeneeded', oldVersion, newVersion), (threw) => {
        tx._busy = tx._active = false;
        if (tx._state === 'finished') return;
        if (threw) _abort(tx, _err('AbortError', 'Uncaught exception in event handler.'));
        else { _wake(tx); _settle(tx); }
      }, req];
    }),
    _ofRequest((area, req, id, oldVersion) => { // Deleted
      _ended(area, id);
      _answer(req, undefined, null);
      return [_versionEvent('success', oldVersion, null), _nothing, req];
    }),
    _ofRequest((area, req, id) => { // Listed
      _ended(area, id);
      req._listed(_H.__brwsr_idb_databases(area.n).map(([name, version]) => ({ name, version })));
    }),
    _ofRequest((area, req, id, oldVersion, newVersion) => [_versionEvent('blocked', oldVersion, newVersion), _nothing, req]),
    _ofRequest((area, req, id) => { // Failed
      _ended(area, id);
      return _refuse(req, _err('UnknownError', 'The database is in use by another process or cannot be written.'));
    }),
    (area, connection, oldVersion, newVersion) => { // VersionChange
      const db = area.connections.get(connection), done = () => { _H.__brwsr_idb_told(area.n, connection); };
      if (!db || db._closed) { done(); return; }
      return _in(db._document, () => [_versionEvent('versionchange', oldVersion, newVersion), done, db]);
    },
    (area, handle) => { // Started
      const tx = area.transactions.get(handle);
      if (!tx) { _H.__brwsr_idb_abort(area.n, handle); return; }
      tx._started = true;
      _wake(tx);
      _settle(tx);
    },
    (area, handle) => { // Refused
      const tx = area.transactions.get(handle);
      if (tx) _in(tx._document, () => _abort(tx, _err('UnknownError', 'The database is in use by another process or cannot be written.')));
    },
    (area) => _import(area.n),
    (area, connection) => { // Ended
      const db = area.connections.get(connection);
      if (!db) return;
      db._closed = true;
      area.connections.delete(connection);
      for (const tx of area.transactions.values()) if (tx._db === db) { tx._queue = []; _finish(tx); }
    },
  ];
  _H.__brwsr_idb_event = (n, type, ...args) => {
    const area = _areas.get(n) || { n, requests: new Map(), transactions: new Map(), connections: new Map() };
    return _told[type](area, ...args);
  };

  // --- Files of older versions: { database: { version, stores: { store: { keyPath, autoIncrement, nextKey, items, indexes } } } } as JSON ---

  function _import(n) {
    let damaged = false;
    try {
      for (const [name, db] of Object.entries(JSON.parse(_H.__brwsr_idb_legacy(n)))) {
        const handle = _H.__brwsr_idb_import(n, name, db.version);
        for (const [s, rec] of Object.entries(db.stores)) {
          const id = _H.__brwsr_idb_id(n), path = rec.keyPath || null, keys = [], unique = new Set();
          _H.__brwsr_idb_create_store(n, handle, id, s, path, !!rec.autoIncrement, rec.nextKey);
          for (const index of Object.values(rec.indexes || {})) {
            const key = [_H.__brwsr_idb_id(n), _toPath(index.keyPath), !!index.multiEntry];
            keys.push(key);
            _H.__brwsr_idb_create_index(n, handle, id, key, index.name, !!index.unique);
          }
          for (const item of Object.values(rec.items)) {
            const key = _key(item.key);
            if (typeof key === 'number') continue; // what no script could ask for
            // Those versions did not look whether a unique index has the key already: then the index does without
            for (let of = keys, code; of; of = code < 0 ? of.filter(k => k[0] !== -code) : null) code = _put(n, handle, id, _prepare(item.value, key, null, false, of), true, null, of);
          }
        }
      }
    } catch (_) { damaged = true; }
    _H.__brwsr_idb_imported(n, damaged);
  }

})(globalThis, this);
)JS"
