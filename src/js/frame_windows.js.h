// The prelude's half of frame_windows.h: window proxies of other runtimes, and what arrives from there
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
// Part of kWebApiPrelude in js_engine.cc

R"JS(
  // --- Windows in other JavaScript runtimes, by number (HTML 7.2.1.3 and 7.2.3) ---
  const _ownWindow = _H.__brwsr_window;
  const _windowParent = _H.__brwsr_window_parent, _windowChild = _H.__brwsr_window_child, _windowLength = _H.__brwsr_window_length;
  const _windowNumber = _H.__brwsr_window_number, _windowHere = _H.__brwsr_window_here, _windowBeyond = _H.__brwsr_window_beyond, _windowNavigate = _H.__brwsr_window_navigate;
  const _farWindows = new Map(); // by number
  let _farWindowsMost = 64;      // then those that are closed go
  const _farBlank = new Set(['then', Symbol.toStringTag, Symbol.hasInstance, Symbol.isConcatSpreadable]);
  function _farError(what) {
    const own = _originKey();
    throw new G.DOMException('Failed to ' + what + ': Blocked a frame with origin "' +
      (own && !own.startsWith('null') ? own : 'null') + '" from accessing a cross-origin frame.', 'SecurityError');
  }
  // members: descriptors by name. extra(prop) gives further ones, extraKeys() their names.
  function _farObject(members, extra, extraKeys) {
    const names = Reflect.ownKeys(members), call = Reflect.apply;
    const find = (prop) => {
      const more = extra && extra(prop);
      if (more) return more;
      if (Object.hasOwn(members, prop)) return { ...members[prop], enumerable: false, configurable: true };
      if (_farBlank.has(prop)) return { value: undefined, writable: false, enumerable: false, configurable: true };
      _farError("read a named property '" + String(prop) + "' from 'Window'");
    };
    const proxy = new Proxy(Object.create(null), {
      getPrototypeOf() { return null; },
      setPrototypeOf(_t, proto) { return proto === null; },
      isExtensible() { return true; },
      preventExtensions() { return false; },
      getOwnPropertyDescriptor(_t, prop) { return find(prop); },
      has(_t, prop) { return !!find(prop); },
      get(_t, prop) {
        const d = find(prop);
        if ('value' in d) return d.value;
        if (!d.get) _farError("read a named property '" + String(prop) + "' from 'Window'");
        return call(d.get, proxy, []);
      },
      set(_t, prop, value) {
        const d = !(extra && extra(prop)) && Object.hasOwn(members, prop) ? members[prop] : null;
        if (!d || !d.set) _farError("set a named property '" + String(prop) + "' on 'Window'");
        call(d.set, proxy, [value]);
        return true;
      },
      deleteProperty(_t, prop) { _farError("delete the property '" + String(prop) + "' from 'Window'"); },
      defineProperty(_t, prop) { _farError("define the property '" + String(prop) + "' on 'Window'"); },
      ownKeys() { return [...(extraKeys ? extraKeys() : []), ...names, ..._farBlank]; }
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
    if (!next.startsWith('javascript:')) _windowNavigate(w, next, !!replace);
  }
  function _farWindow(w) {
    let win = _farWindows.get(w);
    if (win) return win;
    const place = _farObject({
      href: { get: undefined, set(url) { _navigateWindow(w, url, false); } },
      replace: { value: function replace(url) { _navigateWindow(w, url, true); }, writable: false }
    });
    const self = { get() { return win; }, set: undefined };
    const method = (value) => ({ value, writable: false });
    win = _farObject({
      window: self,
      self: self,
      location: { get() { return place; }, set(url) { _navigateWindow(w, url, false); } },
      close: method(function close() {}), // only closes windows that a script opened
      closed: { get() { return _windowParent(w) === undefined; }, set: undefined },
      focus: method(function focus() {}),
      blur: method(function blur() {}),
      frames: self,
      length: { get() { return _windowLength(w); }, set: undefined },
      top: { get() { return _windowParent(w) === undefined ? null : _windowOf(0); }, set: undefined },
      opener: { get() { return null; }, set: undefined },
      parent: { get() { return _windowOf(_windowParent(w)); }, set: undefined },
      postMessage: method(function postMessage(message) { _postFar(w, arguments); })
    }, (prop) => {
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
    return win;
  }
  // As the scripts of this runtime see it: the window itself, or a proxy if it belongs to another one
  function _windowOf(w) {
    if (w === undefined) return null;
    const here = _windowHere(w);
    if (here === true) return G;
    return here ? _H.__brwsr_iframe_window(here) : _farWindow(w);
  }
  // Reaches the windows that are there; the browser opens no new ones for scripts
  function _openWindow(url = '', target = '_blank', features = '') {
    const href = String(url) && _navigationUrl(url), name = String(target) || '_blank';
    const own = _H.__brwsr_running_window(), w = _windowOf(own)?.name === name ? own : _H.__brwsr_window_target(name);
    const win = _windowOf(w);
    if (win && href) {
      if (w === _ownWindow) _navTo(href, false); // adds an entry also while the page is loading, other than location
      else win.location = href;
    }
    return w !== own && /(?:^|[\s,])no(?:opener|referrer)(?!\s*=\s*(?:0|no|false)\s*(?:,|$))/i.test(features) ? null : win;
  }
  if (_ownWindow) { // the document of a frame; its place among the windows never changes
    G.parent = _windowOf(_windowParent(_ownWindow));
    G.top = _windowOf(0);
    G.name = _H.__brwsr_window_name;
  }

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
