// Fullscreen API: promises and events; browser/fullscreen.cc has the state
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

R"JS(
    const _fullEnabled = 0, _fullElement = 1, _fullEnter = 2, _fullLeave = 3; // JsEngine::FullscreenAsk
    const _fullWaits = new Map();
    let _fullNumber = 0;
    const _fullAsk = (what, node, prefixed) => new Promise((resolve, reject) => {
      const id = ++_fullNumber;
      if (_H.__brwsr_fullscreen(what, node, id, prefixed)) _fullWaits.set(id, [resolve, reject]);
      else reject(new TypeError(what === _fullLeave ? "Failed to execute 'exitFullscreen' on 'Document': Document not active" : _fullFault(node)));
    });
    const _fullFault = (el) => !el.isConnected ? 'Element is not connected' : el.localName === 'dialog' ? 'Dialog elements are invalid' : el._brwsr_popover_open ? 'The element is already open as a Popover, and therefore cannot be opened as a fullscreen element.' :
      !el.ownerDocument.fullscreenEnabled ? 'Disallowed by permissions policy' : 'Permissions check failed';
    _H.__brwsr_fullscreen_done = (id, ok) => {
      const wait = _fullWaits.get(id);
      _fullWaits.delete(id);
      if (wait) ok ? wait[0]() : wait[1](new TypeError('fullscreen error'));
    };
    _H.__brwsr_fullscreen_event = (target, failed, prefixed) => {
      if (!failed && target !== target.ownerDocument && target.nodeType === 1 && _H.__brwsr_fullscreen(_fullElement, target) === target) _hidePopoversExcept(target, null, _hides.auto);
      _H.__brwsr_dispatch.call(target, _own('Event', (prefixed ? 'webkit' : '') + 'fullscreen' + (failed ? 'error' : 'change'), { bubbles: true, composed: true }));
    };
    const _fullEnterAt = (el, prefixed) => {
      const p = _fullAsk(_fullEnter, el, prefixed), at = el.isConnected ? el : el.ownerDocument;
      if (!_fullWaits.has(_fullNumber)) _sys.setTimeout(() => _H.__brwsr_fullscreen_event(at, true, prefixed), 0);
      return p;
    };
    const _quietly = (p) => { p.catch(() => {}); }; // the methods with a prefix return nothing
    const _fullMethod = (proto, name, run) => Object.defineProperty(proto, name, { value: { [name]() { return Reflect.apply(run, this, arguments); } }[name], writable: true, enumerable: true, configurable: true });
    _fullMethod(Element.prototype, 'requestFullscreen', function(options) {
      if (!(this instanceof Element)) return Promise.reject(new TypeError('Illegal invocation'));
      const where = "Failed to execute 'requestFullscreen' on 'Element': ";
      if (options !== undefined && options !== null) {
        if (typeof options !== 'object' && typeof options !== 'function') return Promise.reject(new TypeError(where + "The provided value is not of type 'FullscreenOptions'."));
        try {
          const ui = options.navigationUI;
          if (ui !== undefined && !['auto', 'show', 'hide'].includes(`${ui}`)) throw new TypeError(where + "Failed to read the 'navigationUI' property from 'FullscreenOptions': The provided value '" + ui + "' is not a valid enum value of type FullscreenNavigationUI.");
        } catch (e) { return Promise.reject(e); }
      }
      return _fullEnterAt(this, false);
    });
    for (const name of ['webkitRequestFullscreen', 'webkitRequestFullScreen']) _fullMethod(Element.prototype, name, function() { _quietly(_fullEnterAt(this, true)); });
    _fullMethod(Document.prototype, 'exitFullscreen', function() { return _fullAsk(_fullLeave, this, false); });
    for (const name of ['webkitExitFullscreen', 'webkitCancelFullScreen']) _fullMethod(Document.prototype, name, function() { _quietly(_fullAsk(_fullLeave, this, true)); });
    const _fullShown = (d) => _H.__brwsr_fullscreen(_fullElement, d) || null;
    // As the tree of `root` sees it: for what is in a shadow tree that is the host
    const _fullIn = (root, d) => {
      for (let el = _fullShown(d); el;) {
        const top = el.getRootNode();
        if (top === root) return el;
        el = top instanceof ShadowRoot ? top.host : null;
      }
      return null;
    };
    for (const name of ['fullscreenEnabled', 'webkitFullscreenEnabled']) _docAccessor(name, function() { return !!_H.__brwsr_fullscreen(_fullEnabled, this); });
    for (const name of ['fullscreen', 'webkitIsFullScreen']) _docAccessor(name, function() { return !!_fullShown(this); });
    for (const name of ['fullscreenElement', 'webkitFullscreenElement', 'webkitCurrentFullScreenElement']) _docAccessor(name, function() { return _fullIn(this, this); });
    Object.defineProperty(ShadowRoot.prototype, 'fullscreenElement', { get() { return _fullIn(this, this.ownerDocument); }, enumerable: true, configurable: true });
)JS"
