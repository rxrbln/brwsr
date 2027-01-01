// The values of SVG attributes as objects: SVGLength, SVGTransformList, SVGAnimatedRect and others (SVG 2, chapters 4, 8 and 9)
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
// A chunk of js_engine.cc that is loaded with its first use

R"JS(
(function(G, _H) {
  const _hidden = _H.__brwsr_hidden, _members = _H.__brwsr_members, { get: _get, set: _set } = _H.__brwsr_attributes;
  const { DOMMatrix, DOMMatrixReadOnly, DOMPoint, DOMRect, DOMException } = G;
  const fail = (name, text) => { throw new DOMException(text, name); };
  const finite = (v) => {
    v = Math.fround(v);
    if (!isFinite(v)) throw new TypeError('The provided float value is non-finite.');
    return v;
  };
  const need = (args, n) => { if (args.length < n) throw new TypeError(`${n} argument${n > 1 ? 's' : ''} required, but only ${args.length} present.`); };
  const show = (v) => String(+v.toPrecision(6));
  const constants = (C, prefix, names, from = 0) => {
    for (const to of [C, C.prototype]) names.split(' ').forEach((n, i) => Object.defineProperty(to, prefix + n, { value: from + i, enumerable: true }));
  };

  // The attribute that holds a value. `holder` reads it again when it has changed, `fixed` is that of animVal
  class Source {
    constructor(el, attr, initial, fixed) { this.el = el; this.attr = attr; this.initial = initial; this.fixed = fixed; this.text = undefined; this.holder = null; }
    sync() {
      const text = _get(this.el, this.attr);
      const measured = this.initial === 'text'; // textLength: that of the text until it is set
      if (text === this.text && !(measured && text === null)) return;
      this.text = text;
      if (text === null || !this.holder._load(text)) this.holder._load(measured ? String(this.el.getComputedTextLength()) : this.initial);
    }
    changed() { _set(this.el, this.attr, this.text = this.holder._text()); }
  }
  let making = false;
  const make = (C, source) => { making = true; return new C(source); };
  const begin = (o, source) => {
    if (!making) throw new TypeError('Illegal constructor');
    making = false;
    o._source = source || null;
  };
  const read = (o) => { if (o._source) o._source.sync(); };
  const write = (o) => {
    if (!o._source) return;
    if (o._source.fixed) fail('NoModificationAllowedError', 'This object is read-only.');
    o._source.sync();
  };
  const done = (o) => { if (o._source) o._source.changed(); };
  const number = '[-+]?(?:\\d+(?:\\.\\d+)?|\\.\\d+)(?:[eE][-+]?\\d+)?', wsp = '[ \\t\\n\\r\\f]';
  const numberAt = new RegExp(`${wsp}*(?:,${wsp}*)?(${number})`, 'y');
  // [the numbers at the start, whether that is all]
  const numbers = (text) => {
    const out = [];
    let at = 0;
    for (let m; numberAt.lastIndex = at, m = numberAt.exec(text); at = numberAt.lastIndex) out.push(Math.fround(m[1]));
    return [out, !text.slice(at).trim()];
  };

  // Of a length: the size that percentages and units of the font refer to
  const across = new Set('x width cx rx x1 x2 fx dx refX markerWidth'.split(' ')), down = new Set('y height cy ry y1 y2 fy dy refY markerHeight'.split(' '));
  const pixels = (el, name) => { const v = G.getComputedStyle(el)[name]; return v.endsWith('px') ? parseFloat(v) : 0; };
  const viewport = (el) => {
    const svg = el.ownerSVGElement;
    if (!svg) return [pixels(el, 'width'), pixels(el, 'height')];
    const box = svg.viewBox.baseVal;
    if (box.width > 0 && box.height > 0) return [box.width, box.height];
    return svg.ownerSVGElement ? [svg.width.baseVal.value, svg.height.baseVal.value] : viewport(svg);
  };
  const absolute = { '': 1, px: 1, cm: 96 / 2.54, mm: 9.6 / 2.54, q: 2.4 / 2.54, in: 96, pt: 4 / 3, pc: 16 };
  const lengthFactor = (o) => {
    const unit = o._unit, el = o._source && o._source.el;
    if (unit in absolute) return absolute[unit];
    if (unit === 'vw') return G.innerWidth / 100;
    if (unit === 'vh') return G.innerHeight / 100;
    if (!el || !el.isConnected) fail('NotSupportedError', 'Could not resolve relative length.');
    if (unit === 'rem') return pixels(el.ownerDocument.documentElement, 'fontSize');
    if (unit !== '%') return pixels(el, 'fontSize') * (unit === 'em' ? 1 : 0.5);
    const [w, h] = viewport(el), name = o._source.attr;
    return (across.has(name) ? w : down.has(name) ? h : Math.hypot(w, h) * Math.SQRT1_2) / 100;
  };
  // A number with a unit; the place in `units` is the constant of the type
  const quantity = (units, others, factor) => {
    const form = new RegExp(`^${wsp}*(${number})([a-zA-Z%]*)${wsp}*$`);
    const check = (type) => {
      type >>>= 0;
      if (!type || type >= units.length) fail('NotSupportedError', `Cannot use unknown or invalid units (${type}).`);
      return units[type];
    };
    return class {
      constructor(source) { begin(this, source); this._n = 0; this._unit = ''; }
      _load(text) {
        const m = form.exec(text), unit = m && m[2].toLowerCase();
        if (!m || !(units.includes(unit, 1) || others.includes(unit))) return false;
        this._n = Math.fround(m[1]);
        this._unit = unit;
        return true;
      }
      _text() { return show(this._n) + this._unit; }
      _copy() { const c = make(this.constructor); c._n = this._n; c._unit = this._unit; return c; }
      get unitType() { read(this); return Math.max(0, units.indexOf(this._unit, 1)); }
      get value() { read(this); return Math.fround(this._n * factor(this)); }
      set value(v) {
        v = finite(v);
        write(this);
        const f = factor(this);
        this._n = f ? Math.fround(v / f) : v;
        if (!f) this._unit = '';
        done(this);
      }
      get valueInSpecifiedUnits() { read(this); return this._n; }
      set valueInSpecifiedUnits(v) { v = finite(v); write(this); this._n = v; done(this); }
      get valueAsString() { read(this); return this._text(); }
      set valueAsString(v) {
        v = String(v);
        write(this);
        if (!this._load(v)) fail('SyntaxError', `The value provided ('${v}') is invalid.`);
        done(this);
      }
      newValueSpecifiedUnits(type, v) {
        need(arguments, 2);
        v = finite(v);
        write(this);
        this._unit = check(type);
        this._n = v;
        done(this);
      }
      convertToSpecifiedUnits(type) {
        need(arguments, 1);
        write(this);
        const unit = check(type), v = this._n * factor(this);
        this._unit = unit;
        const f = factor(this);
        this._n = f ? Math.fround(v / f) : 0;
        done(this);
      }
    };
  };
  const SVGLength = quantity([null, '', '%', 'em', 'ex', 'px', 'cm', 'mm', 'in', 'pt', 'pc'], ['q', 'rem', 'ch', 'vw', 'vh'], lengthFactor);
  constants(SVGLength, 'SVG_LENGTHTYPE_', 'UNKNOWN NUMBER PERCENTAGE EMS EXS PX CM MM IN PT PC');
  const degrees = { '': 1, deg: 1, rad: 180 / Math.PI, grad: 0.9, turn: 360 };
  const SVGAngle = quantity([null, '', 'deg', 'rad', 'grad'], ['turn'], (o) => degrees[o._unit]);
  constants(SVGAngle, 'SVG_ANGLETYPE_', 'UNKNOWN UNSPECIFIED DEG RAD GRAD');

  class SVGNumber {
    constructor(source) { begin(this, source); this._n = 0; }
    _text() { return show(this._n); }
    _copy() { const c = make(SVGNumber); c._n = this._n; return c; }
    get value() { read(this); return this._n; }
    set value(v) { v = finite(v); write(this); this._n = v; done(this); }
  }

  // SVGPoint and SVGRect are other names of DOMPoint and DOMRect; these belong to an attribute
  const live = (C, Base, names) => {
    for (const name of names) {
      const slot = _hidden + name;
      Object.defineProperty(C.prototype, name, {
        get() { read(this); return this[slot]; }, set(v) { v = finite(v); write(this); this[slot] = v; done(this); }, enumerable: true, configurable: true
      });
    }
    Object.defineProperty(C.prototype, 'constructor', { value: Base, writable: true, configurable: true });
  };
  class LivePoint extends DOMPoint {
    _copy() { return new LivePoint(this.x, this.y); }
    _text() { return show(this._x) + ' ' + show(this._y); }
  }
  live(LivePoint, DOMPoint, ['x', 'y']);
  class LiveRect extends DOMRect {
    _load(text) {
      const [v, all] = numbers(text);
      if (!all || v.length !== 4 || v[2] < 0 || v[3] < 0) return false;
      [this._x, this._y, this._width, this._height] = v;
      return true;
    }
    _text() { return [this._x, this._y, this._width, this._height].map(show).join(' '); }
  }
  live(LiveRect, DOMRect, ['x', 'y', 'width', 'height']);

  const functions = [null, 'matrix', 'translate', 'scale', 'rotate', 'skewX', 'skewY'];
  const matrixOf = ({ _type: type, _args: v }) => {
    if (type === 1) return v;
    if (type === 2) return [1, 0, 0, 1, v[0], v[1]];
    if (type === 3) return [v[0], 0, 0, v[1], 0, 0];
    if (type > 4) { const t = Math.tan(v[0] * Math.PI / 180); return type === 5 ? [1, 0, t, 1, 0, 0] : [1, t, 0, 1, 0, 0]; }
    const m = new DOMMatrix([1, 0, 0, 1, v[1], v[2]]).rotateSelf(v[0]).translateSelf(-v[1], -v[2]);
    return [m.a, m.b, m.c, m.d, m.e, m.f];
  };
  const parts = ['a', 'b', 'c', 'd', 'e', 'f'], accessorOf = (name) => Object.getOwnPropertyDescriptor(DOMMatrix.prototype, name);
  class LiveMatrix extends DOMMatrix {}
  const fill = (m) => { read(m._transform); const v = matrixOf(m._transform); parts.forEach((k, i) => accessorOf(k).set.call(m, v[i])); };
  const keep = (m, change) => {
    write(m._transform);
    fill(m);
    const result = change();
    setTo(m._transform, 1, parts.map((k) => accessorOf(k).get.call(m)));
    return result;
  };
  for (const k of parts) Object.defineProperty(LiveMatrix.prototype, k, {
    get() { fill(this); return accessorOf(k).get.call(this); }, set(v) { v = finite(v); keep(this, () => accessorOf(k).set.call(this, v)); }, enumerable: true, configurable: true
  });
  for (const name of Object.getOwnPropertyNames(DOMMatrix.prototype)) if (/Self$|^setMatrixValue$/.test(name)) {
    const change = DOMMatrix.prototype[name];
    Object.defineProperty(LiveMatrix.prototype, name, { value: { [name](...v) { return this._inside ? change.apply(this, v) : keep(this, () => {
      this._inside = true;
      try { return change.apply(this, v); } finally { this._inside = false; }
    }); } }[name], writable: true, configurable: true });
  }
  Object.defineProperty(LiveMatrix.prototype, 'constructor', { value: DOMMatrix, writable: true, configurable: true });

  const setTo = (t, type, args) => { write(t); t._type = type; t._args = args; done(t); };
  class SVGTransform {
    constructor(source) { begin(this, source); this._type = 1; this._args = [1, 0, 0, 1, 0, 0]; this._matrix = null; }
    _text() {
      const v = this._args;
      return functions[this._type] + '(' + (this._type === 4 && !v[1] && !v[2] ? v.slice(0, 1) : v).map(show).join(' ') + ')';
    }
    _copy() { const c = make(SVGTransform); c._type = this._type; c._args = this._args.slice(); return c; }
    get type() { read(this); return this._type; }
    get angle() { read(this); return this._type > 3 ? this._args[0] : 0; }
    get matrix() {
      if (!this._matrix) (this._matrix = new LiveMatrix())._transform = this;
      fill(this._matrix);
      return this._matrix;
    }
    setMatrix(matrix) { need(arguments, 1); const m = DOMMatrixReadOnly.fromMatrix(matrix); setTo(this, 1, parts.map((k) => finite(m[k]))); }
    setTranslate(tx, ty) { need(arguments, 2); setTo(this, 2, [finite(tx), finite(ty)]); }
    setScale(sx, sy) { need(arguments, 2); setTo(this, 3, [finite(sx), finite(sy)]); }
    setRotate(angle, cx, cy) { need(arguments, 3); setTo(this, 4, [finite(angle), finite(cx), finite(cy)]); }
    setSkewX(angle) { need(arguments, 1); setTo(this, 5, [finite(angle)]); }
    setSkewY(angle) { need(arguments, 1); setTo(this, 6, [finite(angle)]); }
  }
  constants(SVGTransform, 'SVG_TRANSFORM_', 'UNKNOWN MATRIX TRANSLATE SCALE ROTATE SKEWX SKEWY');
  const transform = (type, args) => { const t = make(SVGTransform); t._type = type; t._args = args; return t; };
  const transformAt = new RegExp(`[, \\t\\n\\r\\f]*(${functions.slice(1).join('|')})${wsp}*\\(([^()]*)\\)`, 'y');
  const parseTransforms = (text) => {
    const out = [];
    let at = 0;
    for (let m; transformAt.lastIndex = at, m = transformAt.exec(text); at = transformAt.lastIndex) {
      const type = functions.indexOf(m[1]), [v, all] = numbers(m[2]), n = v.length;
      if (!all || !(type === 1 ? n === 6 : type < 4 ? n === 1 || n === 2 : type === 4 ? n === 1 || n === 3 : n === 1)) return null;
      if (type === 2 && n === 1) v.push(0);
      if (type === 3 && n === 1) v.push(v[0]);
      if (type === 4 && n === 1) v.push(0, 0);
      out.push(transform(type, v));
    }
    return text.slice(at).trim() ? null : out;
  };

  class SVGPreserveAspectRatio {
    constructor(source) { begin(this, source); this._align = 6; this._meetOrSlice = 1; }
    _load(text) {
      const m = /^\s*(?:none|x(Min|Mid|Max)Y(Min|Mid|Max))(?:\s+(meet|slice))?\s*$/.exec(text), at = ['Min', 'Mid', 'Max'];
      if (!m) return false;
      this._align = m[1] ? 2 + at.indexOf(m[1]) + 3 * at.indexOf(m[2]) : 1;
      this._meetOrSlice = m[3] === 'slice' ? 2 : 1;
      return true;
    }
    _text() {
      const at = ['Min', 'Mid', 'Max'], a = this._align - 2;
      return (a < 0 ? 'none' : `x${at[a % 3]}Y${at[Math.trunc(a / 3)]}`) + (a < 0 && this._meetOrSlice === 1 ? '' : this._meetOrSlice === 2 ? ' slice' : ' meet');
    }
    get align() { read(this); return this._align; }
    set align(v) {
      v &= 0xffff;
      write(this);
      if (v < 1 || v > 10) fail('NotSupportedError', 'The alignment provided is invalid.');
      this._align = v;
      done(this);
    }
    get meetOrSlice() { read(this); return this._meetOrSlice; }
    set meetOrSlice(v) {
      v &= 0xffff;
      write(this);
      if (v < 1 || v > 2) fail('NotSupportedError', 'The meetOrSlice provided is invalid.');
      this._meetOrSlice = v;
      done(this);
    }
  }
  constants(SVGPreserveAspectRatio, 'SVG_PRESERVEASPECTRATIO_', 'UNKNOWN NONE XMINYMIN XMIDYMIN XMAXYMIN XMINYMID XMIDYMID XMAXYMID XMINYMAX XMIDYMAX XMAXYMAX');
  constants(SVGPreserveAspectRatio, 'SVG_MEETORSLICE_', 'UNKNOWN MEET SLICE');

  // SVG 2, 4.5.11: lists. `is` tells an item, `parse` gives the items of a text, or null
  const indexOf = (k) => typeof k === 'string' && /^(?:0|[1-9]\d{0,9})$/.test(k) ? +k : -1;
  const traps = {
    get(t, k, r) { const i = indexOf(k); if (i < 0) return Reflect.get(t, k, t); read(t); return t._items[i]; },
    has(t, k) { const i = indexOf(k); if (i < 0) return Reflect.has(t, k); read(t); return i < t._items.length; },
    set(t, k, v) { const i = indexOf(k); if (i < 0) return Reflect.set(t, k, v, t); t.replaceItem(v, i); return true; },
    deleteProperty(t, k) { const i = indexOf(k); if (i < 0) return Reflect.deleteProperty(t, k); read(t); return i >= t._items.length; },
    ownKeys(t) { read(t); return [...t._items.keys()].map(String).concat(Reflect.ownKeys(t)); },
    getOwnPropertyDescriptor(t, k) {
      const i = indexOf(k);
      if (i < 0) return Reflect.getOwnPropertyDescriptor(t, k);
      read(t);
      return i < t._items.length ? { value: t._items[i], writable: true, enumerable: true, configurable: true } : undefined;
    }
  };
  const list = (kind, is, parse, gap = ' ') => {
    const bound = (o, i) => { if (i >= o._items.length) fail('IndexSizeError', `The index provided (${i}) is greater than or equal to the maximum bound (${o._items.length}).`); };
    const loose = (item) => { if (is) item._source = null; };
    const take = (o, item) => { // one that is in a list already stays there
      if (!is) return String(item);
      if (!is(item)) throw new TypeError(`parameter 1 is not of type '${kind}'.`);
      if (item._source) item = item._copy();
      item._source = o._source;
      return item;
    };
    const C = class {
      constructor(source) { begin(this, source); this._items = []; }
      _load(text) {
        const items = parse(text);
        if (!items) return false;
        this._items.forEach(loose);
        this._items = items;
        if (is) for (const item of items) item._source = this._source;
        return true;
      }
      _text() { return this._items.map((item) => is ? item._text() : item).join(gap); }
      get length() { read(this); return this._items.length; }
      get numberOfItems() { read(this); return this._items.length; }
      clear() { write(this); this._items.forEach(loose); this._items = []; done(this); }
      initialize(item) { need(arguments, 1); write(this); item = take(this, item); this._items.forEach(loose); this._items = [item]; done(this); return item; }
      getItem(index) { need(arguments, 1); index >>>= 0; read(this); bound(this, index); return this._items[index]; }
      insertItemBefore(item, index) { need(arguments, 2); write(this); item = take(this, item); this._items.splice(index >>> 0, 0, item); done(this); return item; }
      replaceItem(item, index) {
        need(arguments, 2);
        index >>>= 0;
        write(this);
        bound(this, index);
        item = take(this, item);
        loose(this._items[index]);
        this._items[index] = item;
        done(this);
        return item;
      }
      removeItem(index) { need(arguments, 1); index >>>= 0; write(this); bound(this, index); const [item] = this._items.splice(index, 1); loose(item); done(this); return item; }
      appendItem(item) { need(arguments, 1); write(this); item = take(this, item); this._items.push(item); done(this); return item; }
    };
    Object.defineProperty(C.prototype, Symbol.iterator, { value: Array.prototype[Symbol.iterator], writable: true, configurable: true });
    return C;
  };
  const inList = (C) => (v) => v instanceof C;
  const SVGNumberList = list('SVGNumber', inList(SVGNumber), (text) => {
    const [v, all] = numbers(text);
    return all ? v.map((n) => { const item = make(SVGNumber); item._n = n; return item; }) : null;
  });
  const SVGLengthList = list('SVGLength', inList(SVGLength), (text) => {
    const out = text.split(/[, \t\n\r\f]+/).filter(Boolean).map((one) => { const item = make(SVGLength); return item._load(one) ? item : null; });
    return out.includes(null) ? null : out;
  });
  const SVGPointList = list('SVGPoint', inList(LivePoint), (text) => {
    const [v] = numbers(text), out = []; // up to the first fault
    for (let i = 0; i + 1 < v.length; i += 2) out.push(new LivePoint(v[i], v[i + 1]));
    return out;
  });
  const SVGTransformList = list('SVGTransform', inList(SVGTransform), parseTransforms);
  Object.defineProperties(SVGTransformList.prototype, Object.getOwnPropertyDescriptors({
    createSVGTransformFromMatrix(matrix) { need(arguments, 1); const t = make(SVGTransform); t.setMatrix(matrix); return t; },
    consolidate() {
      write(this);
      if (!this._items.length) return null;
      const m = this._items.reduce((all, t) => all.multiplySelf(new DOMMatrix(matrixOf(t))), new DOMMatrix());
      return this.initialize(transform(1, parts.map((k) => m[k])));
    }
  }));
  const SVGStringList = list('String', null, (text) => text.split(/[, \t\n\r\f]+/).filter(Boolean));
  const SVGLanguageList = list('String', null, (text) => text.split(',').map((s) => s.trim()).filter(Boolean), ',');
  Object.setPrototypeOf(SVGLanguageList.prototype, SVGStringList.prototype);
  Object.defineProperty(SVGLanguageList.prototype, 'constructor', { value: SVGStringList, writable: true, configurable: true });

  // SVG 2, 4.5: the objects of elements
  const held = (C, el, attr, initial, fixed) => {
    const source = new Source(el, attr, initial, fixed), o = C === LiveRect ? new LiveRect() : make(C);
    o._source = source;
    source.holder = o;
    return o._items ? new Proxy(o, traps) : o;
  };
  const animated = {};
  for (const [kind, name, Value] of [['L', 'SVGAnimatedLength', SVGLength], ['A', 'SVGAnimatedAngle', SVGAngle], ['R', 'SVGAnimatedRect', LiveRect], ['P', 'SVGAnimatedPreserveAspectRatio', SVGPreserveAspectRatio],
    ['T', 'SVGAnimatedTransformList', SVGTransformList], ['l', 'SVGAnimatedLengthList', SVGLengthList], ['n', 'SVGAnimatedNumberList', SVGNumberList]]) {
    const C = G[name] = class {
      constructor(el, attr, initial) {
        if (!making) throw new TypeError('Illegal constructor');
        making = false;
        this._baseVal = held(Value, el, attr, initial, false);
        this._animVal = held(Value, el, attr, initial, true);
      }
    };
    _members(C, 'baseVal animVal');
    animated[kind] = (el, attr, initial) => { making = true; return new C(el, attr, initial); };
  }
  // Two numbers, the second one may be missing
  const integer = '[-+]?\\d+';
  const pair = (text, initial, one = number) => {
    const m = text === null ? null : new RegExp(`^${wsp}*(${one})(?:(?:${wsp}+|${wsp}*,${wsp}*)(${one}))?${wsp}*$`).exec(text);
    const to = one === integer ? Number : Math.fround;
    return m ? [to(m[1]), to(m[2] ?? m[1])] : [+initial, +initial];
  };
  const both = (x, y, to = show) => x === y ? to(x) : to(x) + ' ' + to(y);
  _H.__brwsr_svg_pair = (el, attr, x, y) => _set(el, attr, both(finite(x), finite(y)));
  // [name, reads the text, checks and writes a value]
  for (const [kind, name, from, to] of [
    ['#', 'SVGAnimatedNumber', (text, initial) => { const m = new RegExp(`^${wsp}*(${number})(%?)${wsp}*$`).exec(text); return Math.fround(m ? m[1] / (m[2] ? 100 : 1) : initial); }, (v) => show(finite(v))],
    ['1', 'SVGAnimatedNumber', (text, initial) => pair(text, initial)[0], (v, initial, text) => both(finite(v), pair(text, initial)[1])],
    ['2', 'SVGAnimatedNumber', (text, initial) => pair(text, initial)[1], (v, initial, text) => both(pair(text, initial)[0], finite(v))],
    ['I', 'SVGAnimatedInteger', (text, initial) => pair(text, initial, integer)[0], (v) => String(v | 0)],
    ['i', 'SVGAnimatedInteger', (text, initial) => pair(text, initial, integer)[0], (v, initial, text) => both(v | 0, pair(text, initial, integer)[1], String)],
    ['j', 'SVGAnimatedInteger', (text, initial) => pair(text, initial, integer)[1], (v, initial, text) => both(pair(text, initial, integer)[0], v | 0, String)],
    ['B', 'SVGAnimatedBoolean', (text) => text === 'true', (v) => String(!!v)],
    // Values behind the second comma have no number
    ['E', 'SVGAnimatedEnumeration', (text, initial) => { const [all, at, other] = initial.split(','), i = all.split('/').indexOf(text); return i >= 0 ? i + 1 : other && text === other ? 0 : +at; }, (v, initial) => {
      const all = initial.split(',')[0].split('/');
      v &= 0xffff;
      if (!v) throw new TypeError('The enumeration value provided is 0, which is not settable.');
      if (v > all.length) throw new TypeError(`The enumeration value provided (${v}) is larger than the largest allowed value (${all.length}).`);
      return all[v - 1];
    }],
    ['O', 'SVGAnimatedEnumeration', (text) => text !== null && /^auto(-start-reverse)?$/.test(text.trim()) ? 1 : 2, (v) => {
      v &= 0xffff;
      if (v !== 1 && v !== 2) throw new TypeError(v ? `The enumeration value provided (${v}) is larger than the largest allowed value (2).` : 'The enumeration value provided is 0, which is not settable.');
      return v === 1 ? 'auto' : '0';
    }],
    ['S', 'SVGAnimatedString', (text) => text === null ? '' : text, String]]) {
    const C = G[name] = G[name] || class {
      constructor(el, attr, initial, from, to) {
        if (!making) throw new TypeError('Illegal constructor');
        making = false;
        this._el = el; this._attr = attr; this._initial = initial; this._from = from; this._to = to;
      }
      get baseVal() { return this._from(_get(this._el, this._attr()), this._initial); }
      set baseVal(v) { v = this._to(v, this._initial, _get(this._el, this._attr())); _set(this._el, this._attr(), v); }
      get animVal() { return this.baseVal; }
    };
    animated[kind] = (el, attr, initial) => { making = true; return new C(el, typeof attr === 'function' ? attr : () => attr, initial, from, to); };
  }
  animated.C = (el) => animated.S(el, 'class');
  // SVG 2, 4.5.5: xlink:href counts as long as there is no href
  animated.H = (el) => animated.S(el, () => _get(el, 'href') === null && _get(el, 'xlink:href') !== null ? 'xlink:href' : 'href');
  animated.a = (el) => animated.A(el, 'orient', '0');
  animated.s = (el, attr) => held(attr === 'systemLanguage' ? SVGLanguageList : SVGStringList, el, attr, '', false);
  animated.p = (el) => held(SVGPointList, el, 'points', '', false);
  animated.q = (el) => held(SVGPointList, el, 'points', '', true);
  _H.__brwsr_svg_animated = (el, name, kind, initial) => animated[kind](el, name, initial);
  _H.__brwsr_svg_make = { Length: () => make(SVGLength), Number: () => make(SVGNumber), Angle: () => make(SVGAngle), Transform: () => make(SVGTransform), Point: () => new LivePoint() };

  class SVGUnitTypes { constructor() { throw new TypeError('Illegal constructor'); } }
  constants(SVGUnitTypes, 'SVG_UNIT_TYPE_', 'UNKNOWN USERSPACEONUSE OBJECTBOUNDINGBOX');
  Object.assign(G, { SVGLength, SVGAngle, SVGNumber, SVGTransform, SVGPreserveAspectRatio, SVGNumberList, SVGLengthList, SVGPointList, SVGTransformList, SVGStringList, SVGUnitTypes });
})(globalThis, this);
)JS"
