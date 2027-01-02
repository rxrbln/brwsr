// Classes of events (DOM 2.2, UI Events, HTML and others); events.h keeps their fields
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
// Part of kWebApiPrelude in js_engine.cc

R"JS(
  const _evSet = _H.__brwsr_event_set, _evGet = _H.__brwsr_event_get;
  const _events = _H.__brwsr_event_classes = Object.create(null); // whatever a page puts in their place
  const _evMembers = new WeakMap(); // class: { member: conversion }
  const _evTag = (C, name, W = null) => { // W: what a frame has of its own
    Object.defineProperty(C, 'name', { value: name, configurable: true });
    Object.defineProperty(C.prototype, Symbol.toStringTag, { value: name, configurable: true });
    if (W) { W[name] = C; return; }
    _events[name] = C;
    Object.defineProperty(G, name, { value: C, writable: true, enumerable: false, configurable: true });
  };
  const _evConst = (C, values) => {
    for (const o of [C, C.prototype]) for (const k in values) Object.defineProperty(o, k, { value: values[k], enumerable: true });
  };
  const _evRead = (C, name, value) => Object.defineProperty(C.prototype, name, { get: _H.__brwsr_event_getter(name, value), enumerable: true, configurable: true });
  _H.__brwsr_is_trusted = _H.__brwsr_event_getter('trusted', false);
  class Event {
    constructor(type, init = undefined) {
      if (!arguments.length) throw new TypeError("Failed to construct 'Event': 1 argument required, but only 0 present.");
      if (init !== undefined && init !== null && typeof init !== 'object' && typeof init !== 'function')
        throw new TypeError("Failed to construct 'Event': The provided value is not of type 'EventInit'.");
      _H.__brwsr_event_start(this, String(type), init ? (init.bubbles ? 1 : 0) | (init.cancelable ? 2 : 0) | (init.composed ? 4 : 0) : 0, false);
    }
    get srcElement() { return this.target; }
    get returnValue() { return !this.defaultPrevented; }
    set returnValue(v) { if (!v) this.preventDefault(); }
    get cancelBubble() { return !!_evGet(this, 'stopProp'); }
    set cancelBubble(v) { if (v) this.stopPropagation(); }
    composedPath() { const path = _evGet(this, 'path'); return path ? path.slice() : []; }
    preventDefault() { if (this.cancelable && !_evGet(this, 'inPassive')) _evSet(this, 'defaultPrevented', true); }
    stopPropagation() { _evSet(this, 'stopProp', true); }
    stopImmediatePropagation() {
      _evSet(this, 'stopProp', true); _evSet(this, 'stopImm', true);
    }
    initEvent(type, bubbles, cancelable) {
      if (!arguments.length) throw new TypeError("Failed to execute 'initEvent' on 'Event': 1 argument required, but only 0 present.");
      _evInit(this, type, bubbles, cancelable);
    }
  }
  // False while the event is on its way
  function _evInit(ev, type, bubbles, cancelable) {
    if (ev.eventPhase) return false;
    for (const k of ['uninitialized', 'stopProp', 'stopImm', 'defaultPrevented', 'trusted', 'ofBrowser']) _evSet(ev, k, false);
    _evSet(ev, 'target', null);
    _evSet(ev, 'type', String(type)); _evSet(ev, 'bubbles', !!bubbles); _evSet(ev, 'cancelable', !!cancelable);
    return true;
  }
  for (const k of ['type', 'target', 'currentTarget', 'eventPhase', 'bubbles', 'cancelable', 'defaultPrevented', 'composed', 'timeStamp']) _evRead(Event, k);
  for (const k of ['srcElement', 'returnValue', 'cancelBubble', 'composedPath', 'preventDefault', 'stopPropagation', 'stopImmediatePropagation', 'initEvent'])
    Object.defineProperty(Event.prototype, k, { enumerable: true });
  _evConst(Event, { NONE: 0, CAPTURING_PHASE: 1, AT_TARGET: 2, BUBBLING_PHASE: 3 });
  _evMembers.set(Event, {});
  _evTag(Event, 'Event');

  const _any = (v) => v, _bool = (v) => !!v, _long = (v) => v | 0, _text = String, _textOrNull = (v) => v === null ? null : String(v);
  const _double = (v) => { const n = +v; if (!isFinite(n)) throw new TypeError('The provided double value is non-finite.'); return n; };
  // members: { name: [value without init, conversion, whether init has to have it] }
  function _eventClass(name, Base, members, W = null) {
    const names = Object.keys(members), needs = names.filter((k) => members[k][2]);
    const missing = (k) => { throw new TypeError("Failed to construct '" + name + "': Failed to read the '" + k + "' property from '" + name + "Init': Required member is undefined."); };
    const C = class extends Base {
      constructor(type, init = undefined) {
        if (!arguments.length) throw new TypeError("Failed to construct '" + name + "': 1 argument required, but only 0 present.");
        if (needs.length && arguments.length < 2) throw new TypeError("Failed to construct '" + name + "': 2 arguments required, but only 1 present.");
        super(type, init);
        if (init) for (const k of names) { const v = init[k]; if (v !== undefined) _evSet(this, k, members[k][1](v)); else if (members[k][2]) missing(k); }
        else if (needs.length) missing(needs[0]);
      }
    };
    const all = { ..._evMembers.get(Base) };
    for (const k of names) { _evRead(C, k, members[k][0]); all[k] = members[k][1]; }
    _evMembers.set(C, all);
    if (needs.length) Object.defineProperty(C, 'length', { value: 2, configurable: true });
    _evTag(C, name, W);
    return C;
  }
  _H.__brwsr_event_class = (name, members, W) => _eventClass(name, Event, members, W); // for parts that load later
  const _keys = { ctrlKey: [false, _bool], shiftKey: [false, _bool], altKey: [false, _bool], metaKey: [false, _bool] };
  const _zero = [0, _long], _real = [0, _double], _empty = ['', _text], _nothing = [null, _any], _no = [false, _bool];

  const CustomEvent = _eventClass('CustomEvent', Event, { detail: _nothing });
  const UIEvent = _eventClass('UIEvent', Event, { view: _nothing, detail: _zero });
  const MouseEvent = _eventClass('MouseEvent', UIEvent, {
    screenX: _real, screenY: _real, clientX: _real, clientY: _real, ..._keys, button: _zero, buttons: _zero, relatedTarget: _nothing, movementX: _real, movementY: _real
  });
  const PointerEvent = _eventClass('PointerEvent', MouseEvent, {
    pointerId: _zero, width: [1, _double], height: [1, _double], pressure: _real, tangentialPressure: _real, tiltX: _zero, tiltY: _zero, twist: _zero,
    altitudeAngle: [Math.PI / 2, _double], azimuthAngle: _real, pointerType: _empty, isPrimary: _no
  });
  const KeyboardEvent = _eventClass('KeyboardEvent', UIEvent, { key: _empty, code: _empty, location: _zero, ..._keys, repeat: _no, isComposing: _no, charCode: _zero, keyCode: _zero });
  const FocusEvent = _eventClass('FocusEvent', UIEvent, { relatedTarget: _nothing });
  const InputEvent = _eventClass('InputEvent', UIEvent, { data: [null, _textOrNull], inputType: _empty, isComposing: _no, dataTransfer: _nothing });
  const CompositionEvent = _eventClass('CompositionEvent', UIEvent, { data: _empty });
  let _evMaking = false; // in createEvent()
  class TextEvent extends UIEvent {
    constructor(type) {
      if (!_evMaking) throw new TypeError("Failed to construct 'TextEvent': Illegal constructor");
      super(type);
    }
    initTextEvent(type, bubbles, cancelable, view = null, data = 'undefined') {
      if (!arguments.length) throw new TypeError("Failed to execute 'initTextEvent' on 'TextEvent': 1 argument required, but only 0 present.");
      if (!_evInit(this, type, bubbles, cancelable)) return;
      _evSet(this, 'view', view); _evSet(this, 'data', String(data));
    }
  }
  _evRead(TextEvent, 'data', '');
  Object.defineProperty(TextEvent.prototype, 'initTextEvent', { enumerable: true });
  _evTag(TextEvent, 'TextEvent');
  {
    // Three numbers or null each, objects of their own
    const axes = (name, keys) => {
      const C = class { constructor() { throw new TypeError('Illegal constructor'); } }, values = new WeakMap();
      for (const k of keys) Object.defineProperty(C.prototype, k, { get() { return values.get(this)[k]; }, enumerable: true, configurable: true });
      Object.defineProperty(C, 'name', { value: name, configurable: true });
      Object.defineProperty(C.prototype, Symbol.toStringTag, { value: name, configurable: true });
      Object.defineProperty(G, name, { value: C, writable: true, enumerable: false, configurable: true });
      return [null, (init) => {
        if (init === null) return null;
        const o = Object.create(C.prototype), v = {};
        for (const k of keys) v[k] = init[k] === undefined || init[k] === null ? null : _double(init[k]);
        values.set(o, v);
        return o;
      }];
    };
    const acceleration = axes('DeviceMotionEventAcceleration', ['x', 'y', 'z']), angles = ['alpha', 'beta', 'gamma'];
    _eventClass('DeviceMotionEvent', Event, {
      acceleration, accelerationIncludingGravity: acceleration, rotationRate: axes('DeviceMotionEventRotationRate', angles), interval: _real
    });
    const angle = [null, (v) => v === null ? null : _double(v)];
    _eventClass('DeviceOrientationEvent', Event, { alpha: angle, beta: angle, gamma: angle, absolute: _no });
  }
  const WheelEvent = _eventClass('WheelEvent', MouseEvent, { deltaX: _real, deltaY: _real, deltaZ: _real, deltaMode: _zero, wheelDeltaX: _zero, wheelDeltaY: _zero });
  // Not in the standard, but all browsers have it, as in Chromium: 120 for a notch up, and an event of a script takes its delta
  for (const k of ['X', 'Y']) Object.defineProperty(WheelEvent.prototype, 'wheelDelta' + k, { get() { return _evGet(this, 'wheelDelta' + k) || this['delta' + k] | 0; }, set: undefined });
  Object.defineProperty(WheelEvent.prototype, 'wheelDelta', { get() { return this.wheelDeltaY || this.wheelDeltaX; }, set: undefined, enumerable: true, configurable: true });
  const DragEvent = _eventClass('DragEvent', MouseEvent, { dataTransfer: _nothing });
  const TouchEvent = _eventClass('TouchEvent', UIEvent, {
    touches: [Object.freeze([]), Array.from], targetTouches: [Object.freeze([]), Array.from], changedTouches: [Object.freeze([]), Array.from], ..._keys
  });
  _eventClass('HashChangeEvent', Event, { oldURL: _empty, newURL: _empty });
  _eventClass('PopStateEvent', Event, { state: _nothing, hasUAVisualTransition: _no });
  _eventClass('PageTransitionEvent', Event, { persisted: _no });
  const ErrorEvent = _eventClass('ErrorEvent', Event, { message: _empty, filename: _empty, lineno: _zero, colno: _zero, error: [undefined, _any] });
  _eventClass('PromiseRejectionEvent', Event, { promise: _nothing, reason: [undefined, _any] });
  const MessageEvent = _eventClass('MessageEvent', Event, {
    data: _nothing, origin: _empty, lastEventId: _empty, source: _nothing, ports: [Object.freeze([]), (v) => Object.freeze(Array.from(v))]
  });
  const StorageEvent = _eventClass('StorageEvent', Event, {
    key: [null, _textOrNull], oldValue: [null, _textOrNull], newValue: [null, _textOrNull], url: _empty, storageArea: _nothing
  });
  _eventClass('AnimationEvent', Event, { animationName: _empty, elapsedTime: _real, pseudoElement: _empty });
  _eventClass('TransitionEvent', Event, { propertyName: _empty, elapsedTime: _real, pseudoElement: _empty });
  const ClipboardEvent = _eventClass('ClipboardEvent', Event, { clipboardData: _nothing });
  const ToggleEvent = _eventClass('ToggleEvent', Event, { oldState: _empty, newState: _empty });
  const PictureInPictureEvent = _eventClass('PictureInPictureEvent', Event, { pictureInPictureWindow: _nothing });
  const ProgressEvent = _eventClass('ProgressEvent', Event, { lengthComputable: _no, loaded: _real, total: _real });
  _eventClass('CloseEvent', Event, { wasClean: _no, code: _zero, reason: _empty });
  _eventClass('SubmitEvent', Event, { submitter: _nothing });
  _eventClass('MediaQueryListEvent', Event, { media: _empty, matches: _no });
  _eventClass('SecurityPolicyViolationEvent', Event, {
    documentURI: _empty, referrer: _empty, blockedURI: _empty, violatedDirective: _empty, effectiveDirective: _empty, originalPolicy: _empty, sourceFile: _empty,
    sample: _empty, disposition: ['enforce', _text], statusCode: _zero, lineNumber: _zero, columnNumber: _zero
  });
  _eventClass('TrackEvent', Event, { track: _nothing });
  _eventClass('BlobEvent', Event, { data: _nothing, timecode: _real });
  _eventClass('RTCTrackEvent', Event, { receiver: _nothing, track: _nothing, streams: [Object.freeze([]), (v) => Object.freeze(Array.from(v))], transceiver: _nothing });
  _eventClass('RTCPeerConnectionIceEvent', Event, { candidate: _nothing });
  _eventClass('RTCDataChannelEvent', Event, { channel: _nothing });
  class BeforeUnloadEvent extends Event {
    constructor(type, init) {
      if (!_evMaking) throw new TypeError("Failed to construct 'BeforeUnloadEvent': Illegal constructor");
      super(type, init);
    }
  }
  _evTag(BeforeUnloadEvent, 'BeforeUnloadEvent');
  Object.defineProperty(BeforeUnloadEvent.prototype, 'returnValue', {
    get() { return _evGet(this, 'answer') || ''; }, set(v) { _evSet(this, 'answer', String(v)); }, enumerable: true, configurable: true
  });

  _evConst(KeyboardEvent, { DOM_KEY_LOCATION_STANDARD: 0, DOM_KEY_LOCATION_LEFT: 1, DOM_KEY_LOCATION_RIGHT: 2, DOM_KEY_LOCATION_NUMPAD: 3 });
  _evConst(WheelEvent, { DOM_DELTA_PIXEL: 0, DOM_DELTA_LINE: 1, DOM_DELTA_PAGE: 2 });
  {
    const reader = (C, name, get) => Object.defineProperty(C.prototype, name, { get, enumerable: true, configurable: true });
    const method = (C, name, value) => Object.defineProperty(C.prototype, name, { value, writable: true, enumerable: true, configurable: true });
    const inTarget = (ev, at) => { const t = ev.target, p = t && _H.__brwsr_local_point(t, ev.clientX, ev.clientY); return p ? Math.round(p[at]) : at ? ev.clientY : ev.clientX; };
    reader(MouseEvent, 'x', function() { return this.clientX; });
    reader(MouseEvent, 'y', function() { return this.clientY; });
    reader(MouseEvent, 'pageX', function() { return _evGet(this, 'pageX') ?? this.clientX + (G.scrollX || 0); });
    reader(MouseEvent, 'pageY', function() { return _evGet(this, 'pageY') ?? this.clientY + (G.scrollY || 0); });
    reader(MouseEvent, 'offsetX', function() { return inTarget(this, 0); });
    reader(MouseEvent, 'offsetY', function() { return inTarget(this, 1); });
    reader(UIEvent, 'which', function() {
      if (this instanceof KeyboardEvent) return this.keyCode;
      if (!(this instanceof MouseEvent)) return 0;
      return !this.buttons && /(?:move|over|out|enter|leave)$/.test(this.type) ? 0 : this.button + 1;
    });
    const modifiers = { Alt: 'altKey', Control: 'ctrlKey', Meta: 'metaKey', Shift: 'shiftKey' };
    for (const C of [MouseEvent, KeyboardEvent]) method(C, 'getModifierState', function getModifierState(key) { return !!this[modifiers[key]]; });
    method(PointerEvent, 'getCoalescedEvents', function getCoalescedEvents() { return []; });
    method(PointerEvent, 'getPredictedEvents', function getPredictedEvents() { return []; });
    method(InputEvent, 'getTargetRanges', function getTargetRanges() { return []; });
    // init…Event(type, bubbles, cancelable, …) of the older standards
    const legacy = (C, name, args) => method(C, name, function(type, bubbles, cancelable, ...rest) {
      if (!arguments.length) throw new TypeError("Failed to execute '" + name + "': 1 argument required, but only 0 present.");
      if (!_evInit(this, type, bubbles, cancelable)) return;
      const conversions = _evMembers.get(C), blank = new C('');
      args.forEach((k, i) => _evSet(this, k, rest[i] === undefined ? blank[k] : conversions[k](rest[i])));
    });
    legacy(CustomEvent, 'initCustomEvent', ['detail']);
    legacy(UIEvent, 'initUIEvent', ['view', 'detail']);
    legacy(MouseEvent, 'initMouseEvent', ['view', 'detail', 'screenX', 'screenY', 'clientX', 'clientY', 'ctrlKey', 'altKey', 'shiftKey', 'metaKey', 'button', 'relatedTarget']);
    legacy(KeyboardEvent, 'initKeyboardEvent', ['view', 'key', 'location', 'ctrlKey', 'altKey', 'shiftKey', 'metaKey']);
    legacy(CompositionEvent, 'initCompositionEvent', ['view', 'data']);
    legacy(MessageEvent, 'initMessageEvent', ['data', 'origin', 'lastEventId', 'source', 'ports']);
    legacy(StorageEvent, 'initStorageEvent', ['key', 'oldValue', 'newValue', 'url', 'storageArea']);
  }
  // Event handler attributes: each is a listener from the time it was first set (HTML 8.1.8.1)
  // started: called with the object of a new one
  function _handlerAttributes(proto, types, started) {
    for (const type of types) {
      const handlers = new WeakMap();
      Object.defineProperty(proto, 'on' + type, {
        get() { const h = handlers.get(this); return h ? h.fn : null; },
        set(v) {
          const h = handlers.get(this);
          if (v === null || (typeof v !== 'function' && typeof v !== 'object')) {
            if (h) { _H.__brwsr_unlisten.call(this, type, h.run); handlers.delete(this); }
          } else if (h) {
            h.fn = v;
          } else {
            const made = { fn: v, run: function(ev) { if (typeof made.fn === 'function' && made.fn.call(this, ev) === false) ev.preventDefault(); } };
            handlers.set(this, made);
            _H.__brwsr_listen.call(this, type, made.run);
            if (started) started(this);
          }
        },
        enumerable: true, configurable: true
      });
    }
  }
  _H.__brwsr_handler_attributes = _handlerAttributes;
  // An event that the browser sends
  const _own = _H.__brwsr_own_event = (name, type, init, C = _events[name]) => {
    _evMaking = name === 'BeforeUnloadEvent'; // scripts can not construct it
    const ev = new C(type, init);
    _evMaking = false;
    _evSet(ev, 'trusted', true); _evSet(ev, 'ofBrowser', true);
    return ev;
  };
  // Those of DOM 4.5 and the others that Chromium makes
  const _evNames = { events: 'Event', htmlevents: 'Event', svgevents: 'Event', uievents: 'UIEvent', mouseevents: 'MouseEvent' };
  for (const k of ('AnimationEvent BeforeUnloadEvent CloseEvent CompositionEvent CustomEvent DeviceMotionEvent DeviceOrientationEvent DragEvent ErrorEvent Event FocusEvent ' +
      'HashChangeEvent KeyboardEvent MessageEvent MouseEvent PageTransitionEvent PopStateEvent StorageEvent TextEvent TrackEvent TransitionEvent UIEvent WebGLContextEvent ' +
      'WheelEvent TouchEvent').split(' ')) _evNames[k.toLowerCase()] = k;
  function _createEvent(name) {
    const key = String(name).toLowerCase(), found = Object.hasOwn(_evNames, key) && (key !== 'touchevent' || 'ontouchstart' in G) && _evNames[key];
    if (!found) throw new G.DOMException("Failed to execute 'createEvent' on 'Document': The provided event type ('" + name + "') is invalid.", 'NotSupportedError');
    _evMaking = true;
    let ev;
    try { ev = new _events[found](''); } finally { _evMaking = false; }
    _evSet(ev, 'uninitialized', true);
    return ev;
  }
)JS"
