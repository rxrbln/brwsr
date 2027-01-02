// The prelude's half of frame_windows.h: window proxies of other runtimes, and what arrives from there
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
// Part of kWebApiPrelude in js_engine.cc

R"JS(
  // --- Windows in other JavaScript runtimes, by number (HTML 7.2.1.3 and 7.2.3) ---
  const _ownWindow = _H.__brwsr_window, _framed = _H.__brwsr_in_frame;
  const _windowParent = _H.__brwsr_window_parent, _windowChild = _H.__brwsr_window_child, _windowLength = _H.__brwsr_window_length;
  const _windowNumber = _H.__brwsr_window_number, _windowHere = _H.__brwsr_window_here, _windowBeyond = _H.__brwsr_window_beyond, _windowNavigate = _H.__brwsr_window_navigate;
  const _windowTop = _H.__brwsr_window_top, _windowOpener = _H.__brwsr_window_opener, _windowClose = _H.__brwsr_window_close, _windowFocus = _H.__brwsr_window_focus, _windowClosed = _H.__brwsr_window_closed;
  const _farWindows = new Map(); // by number
  let _farWindowsMost = 64;      // then those that are closed go
  const _farBlank = new Set(['then', Symbol.toStringTag, Symbol.hasInstance, Symbol.isConcatSpreadable]);
  function _farError(what) {
    const own = _originKey();
    throw new G.DOMException('Failed to ' + what + ': Blocked a frame with origin "' +
      (own && !own.startsWith('null') ? own : 'null') + '" from accessing a cross-origin frame.', 'SecurityError');
  }
  // members: descriptors by name. extra(prop) gives further ones, extraKeys() their names.
  // near: { realm, here, given } of a window or location whose document has the origin of the one that runs: realm() is
  // its runtime then, here() says which members stay with this side, `given` is how the object is written
  function _farObject(members, near, extra, extraKeys) {
    const names = Reflect.ownKeys(members), call = Reflect.apply;
    const find = (prop) => {
      const more = extra && extra(prop);
      if (more) return more;
      if (Object.hasOwn(members, prop)) return { ...members[prop], enumerable: false, configurable: true };
      if (_farBlank.has(prop)) return { value: undefined, writable: false, enumerable: false, configurable: true };
      _farError("read a named property '" + String(prop) + "' from 'Window'");
    };
    const ask = (realm, op, ...args) => {
      const code = [op, ...near.given];
      for (const v of args) _farWrite(code, v, realm);
      return _farAsk(realm, code);
    };
    const proxy = new Proxy(Object.create(null), {
      getPrototypeOf() {
        const realm = near.realm();
        return realm ? ask(realm, 'getPrototypeOf') : null;
      },
      setPrototypeOf(_t, proto) { return proto === this.getPrototypeOf(); },
      isExtensible() { return true; },
      preventExtensions() { return false; },
      getOwnPropertyDescriptor(_t, prop) {
        const realm = near.realm();
        if (!realm || near.here(prop)) return find(prop);
        const d = ask(realm, 'getOwnPropertyDescriptor', prop);
        if (d) d.configurable = true; // the next document need not have it
        return d;
      },
      has(_t, prop) {
        const realm = near.realm();
        return realm ? ask(realm, 'has', prop) : !!find(prop);
      },
      get(_t, prop, receiver) {
        const realm = near.realm();
        if (realm && !near.here(prop)) return receiver === proxy ? ask(realm, 'get', prop) : ask(realm, 'get', prop, receiver);
        const d = find(prop);
        if ('value' in d) return d.value;
        if (!d.get) _farError("read a named property '" + String(prop) + "' from 'Window'");
        return call(d.get, proxy, []);
      },
      set(_t, prop, value, receiver) {
        const realm = near.realm();
        if (realm && !near.here(prop, true)) return receiver === proxy ? ask(realm, 'set', prop, value) : ask(realm, 'set', prop, value, receiver);
        const d = !(extra && extra(prop)) && Object.hasOwn(members, prop) ? members[prop] : null;
        if (!d || !d.set) _farError("set a named property '" + String(prop) + "' on 'Window'");
        call(d.set, proxy, [value]);
        return true;
      },
      deleteProperty(_t, prop) {
        const realm = near.realm();
        return realm ? ask(realm, 'deleteProperty', prop) : _farError("delete the property '" + String(prop) + "' from 'Window'");
      },
      defineProperty(_t, prop, d) {
        const realm = near.realm();
        if (!realm) _farError("define the property '" + String(prop) + "' on 'Window'");
        const code = ['defineProperty', ...near.given];
        _farWrite(code, prop, realm);
        _farWriteMember(code, d, realm);
        if (!_farAsk(realm, code)) return false;
        if ('configurable' in d && !d.configurable) throw new TypeError("Cannot define the property '" + String(prop) + "' of a WindowProxy for good");
        return true;
      },
      ownKeys() {
        const realm = near.realm();
        return realm ? ask(realm, 'ownKeys') : [...(extraKeys ? extraKeys() : []), ...names, ..._farBlank];
      }
    });
    return proxy;
  }
  // As the document of the running script sees it
  function _navigationUrl(url) {
    try { return new G.URL(String(url), _H.__brwsr_base_uri()).href; }
    catch (_) { throw new G.DOMException("Failed to navigate: '" + url + "' is not a valid URL.", 'SyntaxError'); }
  }
  function _navigateWindow(w, url, replace) {
    const next = _navigationUrl(url);
    const script = next.startsWith('javascript:'), realm = script && _farReach(w);
    if (!script || realm === _realm) _windowNavigate(w, next, !!replace);
    else if (realm) _farAsk(realm, ['set', FAR_PLACE, w, FAR_VALUE, 'href', FAR_VALUE, next]);
  }
  function _farWindow(w) {
    let win = _farWindows.get(w);
    if (win) return win;
    const realm = () => _farReach(w);
    const assign = function assign(url) { _navigateWindow(w, url, false); };
    const place = _farObject({
      href: { get: undefined, set: assign },
      replace: { value: function replace(url) { _navigateWindow(w, url, true); }, writable: false }
    }, { realm, given: [FAR_PLACE, w], here: (prop, sets) => sets ? prop === 'href' : prop === 'replace' || prop === 'assign' },
      (prop) => prop === 'assign' && realm() ? { value: assign, writable: false, enumerable: true, configurable: true } : null);
    _farHomes.set(place, { place: w });
    const self = { get() { return win; }, set: undefined };
    const method = (value) => ({ value, writable: false });
    win = _farObject({
      window: self,
      self: self,
      location: { get() { return place; }, set: assign },
      close: method(function close() { _windowClose(w); }),
      closed: { get() { return _windowClosed(w); }, set: undefined },
      focus: method(function focus() { _windowFocus(w); }),
      blur: method(function blur() {}),
      frames: self,
      length: { get() { return _windowLength(w); }, set: undefined },
      top: { get() { return _windowOf(_windowTop(w)); }, set: undefined },
      opener: { get() { return _windowOf(_windowOpener(w)); }, set: undefined },
      parent: { get() { return _windowOf(_windowParent(w)); }, set: undefined },
      postMessage: method(function postMessage(message) { _postFar(w, arguments); })
    }, { realm, given: [FAR_WINDOW, w], here: (prop, sets) => sets ? prop === 'location' : prop !== 'opener' && _farMembers.has(prop) }, (prop) => {
      if (typeof prop !== 'string') return null;
      const index = /^(0|[1-9]\d*)$/.test(prop);
      const child = _windowChild(w, index ? +prop : prop);
      return child === undefined ? null : { value: _windowOf(child), writable: false, enumerable: index, configurable: true };
    }, () => Array.from({ length: _windowLength(w) }, (_, i) => String(i)));
    if (_farWindows.size >= _farWindowsMost) {
      for (const n of [..._farWindows.keys()]) if (_windowParent(n) === undefined) _farWindows.delete(n);
      _farWindowsMost = Math.max(64, _farWindows.size * 2);
    }
    _farWindows.set(w, win);
    _windowNumbers.set(win, w);
    return win;
  }
  const _farMembers = new Set(['window', 'self', 'location', 'close', 'closed', 'focus', 'blur', 'frames', 'length', 'top', 'opener', 'parent', 'postMessage']);
  const _windowNumbers = new WeakMap(); // of proxies, also those of frames in this runtime
  function _numberOfWindow(v) {
    if (v === G) return _ownWindow;
    const known = _windowNumbers.get(v);
    return typeof known === 'number' || known === undefined ? known : _windowNumber(known); // the iframe
  }
  // As the scripts of this runtime see it: the window itself, or a proxy if it belongs to another one
  function _windowOf(w) {
    if (w === undefined) return null;
    const here = _windowHere(w);
    if (here === true) return G;
    return here ? _H.__brwsr_iframe_window(here) : _farWindow(w);
  }
  // HTML 7.2.2.1: what the third argument of window.open() says, by name
  function _windowFeatures(text) {
    const out = new Map(), blank = '[\\t\\n\\f\\r ]';
    for (const [, name, value] of String(text).matchAll(new RegExp(`([^\\t\\n\\f\\r =,]+)${blank}*(?:=(?:${blank}|=)*([^\\t\\n\\f\\r =,]*))?`, 'g')))
      out.set(name.toLowerCase(), (value || '').toLowerCase());
    return out;
  }
  const _featureOn = (v) => v !== undefined && (v === '' || v === 'yes' || v === 'true' || (parseInt(v, 10) || 0) !== 0);
  const _addressToOpen = (url) => String(url) && _navigationUrl(url); // by the document whose script asks
  function _openWindow(url = '', target = '_blank', features = '') { return _openAddress(_addressToOpen(url), target, features); }
  function _openAddress(href, target, features) {
    const name = String(target) || '_blank', given = _windowFeatures(features);
    const noreferrer = _featureOn(given.get('noreferrer')), noopener = noreferrer || _featureOn(given.get('noopener'));
    const script = href.startsWith('javascript:');
    const own = _H.__brwsr_running_window();
    const w = _H.__brwsr_window_open(script ? '' : href, name, noopener, noreferrer, _windowName(own) === name);
    if (w === undefined) return null;
    const win = _windowOf(w);
    if (script && win) win.location.href = href;
    // Adds an entry also while the page is loading, other than location
    else if (href && w === own && own === _ownWindow && !noreferrer) _navTo(href, false);
    return noopener && w !== own ? null : win;
  }
  if (_framed) { // the document of a frame; its place among the windows never changes
    G.parent = _windowOf(_windowParent(_ownWindow));
    G.top = _windowOf(_windowTop(_ownWindow));
  }
  // Until a script puts something else in their place (Web IDL [Replaceable], and opener)
  const _windowName = _H.__brwsr_window_name, _windowDisown = _H.__brwsr_window_disown;
  Object.defineProperties(G, {
    closed: { get() { return _windowClosed(_ownWindow); }, set: undefined, enumerable: true, configurable: true },
    name: { get() { return _windowName(_ownWindow); }, set(v) { _windowName(_ownWindow, `${v}`); }, enumerable: true, configurable: true },
    opener: {
      get() { return _windowOf(_windowOpener(_ownWindow)); },
      set(v) {
        if (v === null) _windowDisown(_ownWindow);
        else Object.defineProperty(G, 'opener', { value: v, writable: true, enumerable: true, configurable: true });
      },
      enumerable: true, configurable: true
    }
  });

  // From the browser
  _H.__brwsr_frame_event = function(type, oldURL, newURL) {
    if (newURL) _loc = parseUrlParts(newURL);
    _fireWindow(newURL ? _own('HashChangeEvent', type, { oldURL, newURL }) : _own('Event', type));
  };

  _H.__brwsr_frame_resized = function(w, h) {
    G.innerWidth = w;
    G.innerHeight = h;
    G.visualViewport._width = w;
    G.visualViewport._height = h;
    _fireWindow(_own('Event', 'resize'));
    G.visualViewport.dispatchEvent(_own('Event', 'resize'));
    _reportMedia();
  };
  // A frame that has its scripts in this runtime
  _H.__brwsr_inner_resized = function(iframe) {
    const state = _iframeState.get(iframe);
    if (!state) return;
    state.send(_own('Event', 'resize'));
    if (Object.hasOwn(state.own, 'visualViewport')) state.own.visualViewport.dispatchEvent(_own('Event', 'resize'));
    _reportMedia();
  };

  // What is dragged from one runtime to another
  _H.__brwsr_drag_read = function(dt) {
    const out = [dt._effectAllowed, dt._dropEffect];
    for (const [type, value] of dt._dataMap) out.push(type, String(value));
    return out;
  };
  _H.__brwsr_drag_write = function(data, readable) {
    const dt = new DataTransfer();
    dt._effectAllowed = data[0];
    dt._dropEffect = data[1];
    for (let i = 2; i < data.length; i += 2) dt.setData(data[i], readable ? data[i + 1] : '');
    return dt;
  };

  // --- Messages between runtimes ---
  function _wantedOrigin(target) {
    if (target === '*') return target;
    if (target === '/') return _originKey();
    const origin = _urlOrigin(target);
    if (origin === undefined)
      throw new G.DOMException("Failed to execute 'postMessage' on 'Window': Invalid target origin '" + target + "' in a call to 'postMessage'.", 'SyntaxError');
    return origin;
  }
  // Leaves the value with the engine, for the next message; returns the numbers of the ports that go with it
  function _writeMessage(value, transfer) {
    const { ports, buffers, others } = _sortTransfer(transfer), prev = _transferring;
    _transferring = ports;
    try { _H.__brwsr_message_write(value, buffers); }
    finally { _transferring = prev; }
    for (const t of others) _hostClasses.get(_protoOf(t)).release(t);
    return ports.map(_exportPort);
  }
  function _readMessage(ports) {
    const prev = _transferring;
    _transferring = ports;
    try { return _H.__brwsr_message_read(); }
    finally { _transferring = prev; }
  }
  function _postFar(w, given) {
    const [message, target, transfer] = _messageArguments(given), wanted = _wantedOrigin(target);
    _H.__brwsr_message_to_window(w, wanted, _writeMessage(message, transfer));
  }
  // A message whose value cannot be rebuilt here arrives as messageerror
  function _arrive(target, origin, source, ids) {
    const ports = ids.map(_importPort);
    let type = 'message', data = null;
    try { data = _readMessage(ports); } catch (_) { type = 'messageerror'; }
    target.dispatchEvent(_own('MessageEvent', type, { data, origin, source, ports: type === 'message' ? ports : [] }));
  }
  _H.__brwsr_window_message = function(origin, window, source, ids) {
    const target = _windowOf(window);
    if (target) _arrive(target, origin, _windowOf(source), ids);
  };
  _H.__brwsr_channel_message = function(origin, name) {
    const set = _bcRegistry.get(origin + ' ' + name);
    if (!set) return;
    let data, type = 'message';
    try { data = _readMessage([]); } catch (_) { type = 'messageerror'; data = null; }
    for (const ch of [...set])
      _sys.setTimeout(() => {
        if (!ch._closed) ch.dispatchEvent(_own('MessageEvent', type, { data: type === 'message' ? _cloneMessage(data)[0] : null, origin, source: null, ports: [] }));
      }, 0);
  };

  // --- Ports whose other end is in another runtime ---
  // By number of this end. One that is started lives as long as the other end, before that only as long as a script has it.
  const _farPorts = new Map();
  const _Weak = G.WeakRef;
  const _lostPorts = new G.FinalizationRegistry((id) => { if (_farPorts.delete(id)) _H.__brwsr_port_close(id); });
  function _attachPort(port, id) {
    port._far = id;
    _farPorts.set(id, new _Weak(port));
    _lostPorts.register(port, id, port);
    if (port._started) _startFar(port);
  }
  function _startFar(port) {
    _farPorts.set(port._far, port);
    _lostPorts.unregister(port);
    _H.__brwsr_port_start(port._far);
  }
  function _releaseFar(port) {
    _farPorts.delete(port._far);
    _lostPorts.unregister(port);
    port._far = 0;
  }
  _H.__brwsr_port_ended = function(id) {
    const held = _farPorts.get(id), port = held instanceof _Weak ? held.deref() : held;
    if (port) _releaseFar(port);
    else _farPorts.delete(id);
  };
  function _importPort(id) {
    const port = new MessagePort();
    _attachPort(port, id);
    return port;
  }
  // The port leaves this runtime with the messages it did not deliver
  function _exportPort(port) {
    let id = port._far;
    if (id) {
      _releaseFar(port);
    } else {
      const [stays, moves] = _H.__brwsr_port_open(), peer = port._peer;
      for (const item of port._queue)
        try { _H.__brwsr_port_send(stays, _writeMessage(item.data, item.ports)); } catch (_) {}
      if (peer && !peer._closed) {
        peer._peer = null;
        _attachPort(peer, stays);
      } else _H.__brwsr_port_close(stays);
      id = moves;
    }
    port._far = 0;
    port._peer = null;
    port._queue = [];
    port._closed = port._moved = true;
    return id;
  }
  _H.__brwsr_port_message = function(id, ids) {
    const port = _farPorts.get(id); // only started ones get messages
    if (port) _arrive(port, '', null, ids);
  };
)JS"
