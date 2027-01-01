// DOMPoint, DOMMatrix and DOMQuad (Geometry Interfaces Module Level 1)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
// Part of kWebApiPrelude in js_engine.cc

R"JS(
  class DOMPointReadOnly {
    constructor(x = 0, y = 0, z = 0, w = 1) { this._x = +x; this._y = +y; this._z = +z; this._w = +w; }
    static fromPoint(o) { return new this(o?.x, o?.y, o?.z, o?.w); }
    matrixTransform(m) { return DOMMatrixReadOnly.fromMatrix(m).transformPoint(this); }
    toJSON() { return { x: this.x, y: this.y, z: this.z, w: this.w }; }
  }
  class DOMPoint extends DOMPointReadOnly {}
  _members(DOMPointReadOnly, 'x y z w');
  _members(DOMPoint, 'x y z w', Number);

  let _mxOf, _mxSet; // the 16 numbers in columns, and whether the matrix is a 2D one
  class DOMMatrixReadOnly {
    #m = [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1];
    #flat = true;
    static { _mxOf = (o) => o.#m; _mxSet = (o, m, flat) => { o.#m = m; o.#flat = flat; return o; }; }
    constructor(init) {
      if (init === undefined) return;
      if (init !== null && typeof init === 'object' && init[Symbol.iterator]) {
        const v = Array.from(init, Number);
        if (v.length !== 6 && v.length !== 16) throw new TypeError("Failed to construct 'DOMMatrix': The sequence must contain 6 elements for a 2D matrix or 16 elements for a 3D matrix.");
        _mxSet(this, v.length === 6 ? _mxFlat(v) : v, v.length === 6);
      } else {
        const [m, flat] = _mxParse(String(init));
        _mxSet(this, m, flat);
      }
    }
    get is2D() { return this.#flat; }
    get isIdentity() { return this.#m.every((v, i) => v === (i % 5 ? 0 : 1)); }
    static fromMatrix(o) { const [m, flat] = _mxInit(o); return _mxSet(new this(), m, flat); }
    static fromFloat32Array(v) { return new this(v); }
    static fromFloat64Array(v) { return new this(v); }
    scaleNonUniform(sx = 1, sy = 1) { return this.scale(sx, sy, 1); }
    flipX() { return this.multiply({ a: -1 }); }
    flipY() { return this.multiply({ d: -1 }); }
    transformPoint(p) {
      const m = this.#m, v = [p?.x ?? 0, p?.y ?? 0, p?.z ?? 0, p?.w ?? 1].map(Number);
      return new DOMPoint(...[0, 1, 2, 3].map((r) => m[r] * v[0] + m[4 + r] * v[1] + m[8 + r] * v[2] + m[12 + r] * v[3]));
    }
    toFloat32Array() { return new Float32Array(this.#m); }
    toFloat64Array() { return new Float64Array(this.#m); }
    toString() {
      const m = this.#m;
      if (!m.every(isFinite)) throw new G.DOMException('DOMMatrix cannot be serialized with NaN or Infinity values.', 'InvalidStateError');
      return this.#flat ? 'matrix(' + [m[0], m[1], m[4], m[5], m[12], m[13]].join(', ') + ')' : 'matrix3d(' + m.join(', ') + ')';
    }
    toJSON() {
      const o = {};
      for (const k in _mxNames) o[k] = this[k];
      return Object.assign(o, { is2D: this.is2D, isIdentity: this.isIdentity });
    }
  }
  const _mxNames = { a: 0, b: 1, c: 4, d: 5, e: 12, f: 13 };
  for (let i = 0; i < 16; i++) _mxNames['m' + ((i >> 2) + 1) + (i % 4 + 1)] = i;
  const _mxFlat = (v) => [v[0], v[1], 0, 0, v[2], v[3], 0, 0, 0, 0, 1, 0, v[4], v[5], 0, 1];
  const _mxIs2D = (m) => !m[2] && !m[3] && !m[6] && !m[7] && !m[8] && !m[9] && m[10] === 1 && !m[11] && !m[14] && m[15] === 1;
  const _mxMul = (p, q) => q.map((_, i) => { const c = i & 12, r = i & 3; return p[r] * q[c] + p[4 + r] * q[c + 1] + p[8 + r] * q[c + 2] + p[12 + r] * q[c + 3]; });
  // DOMMatrixInit: a is another name of m11, and so on
  function _mxInit(o) {
    if (o instanceof DOMMatrixReadOnly) return [_mxOf(o).slice(), o.is2D];
    const m = [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1], seen = {};
    for (const k in _mxNames) {
      const v = o?.[k], i = _mxNames[k];
      if (v === undefined) continue;
      if (i in seen && seen[i] !== +v && !(v !== v && seen[i] !== seen[i])) throw new TypeError("The '" + k + "' property should equal the one of its other name.");
      m[i] = seen[i] = +v;
    }
    const flat = _mxIs2D(m);
    if (o?.is2D && !flat) throw new TypeError('The is2D member is set to true but the input matrix is a 3d matrix.');
    return [m, o?.is2D === undefined ? flat : !!o.is2D];
  }
  const _mxAxis = (x, y, z, rad) => {
    const n = Math.hypot(x, y, z), exact = (v) => Math.abs(v) < 1e-15 ? 0 : v; // quarter turns have no rest
    if (!n) return null;
    const c = exact(Math.cos(rad)), s = exact(Math.sin(rad)), t = 1 - c;
    x /= n; y /= n; z /= n;
    return [t * x * x + c, t * x * y + s * z, t * x * z - s * y, 0, t * x * y - s * z, t * y * y + c, t * y * z + s * x, 0, t * x * z + s * y, t * y * z - s * x, t * z * z + c, 0, 0, 0, 0, 1];
  };
  const _mxShift = (x, y, z) => [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, x, y, z, 1];
  const _mxScale = (x, y, z) => [x, 0, 0, 0, 0, y, 0, 0, 0, 0, z, 0, 0, 0, 0, 1];
  const _rad = Math.PI / 180;
  // A <transform-list> without relative lengths
  function _mxParse(text) {
    const fail = () => { throw new G.DOMException("Failed to parse '" + text + "'.", 'SyntaxError'); };
    let m = _mxShift(0, 0, 0), flat = true;
    const css = text.trim().toLowerCase();
    if (css === '' || css === 'none') return [m, flat];
    const read = (units) => (s) => {
      const p = /^([-+]?(?:\d+\.?\d*|\.\d+)(?:e[-+]?\d+)?)([a-z%]*)$/.exec(s);
      if (!p || !(p[2] in units || (+p[1] === 0 && !p[2]))) fail();
      return +p[1] * (units[p[2]] ?? 1);
    };
    const num = read({ '': 1 }), part = read({ '': 1, '%': 0.01 }), angle = read({ deg: _rad, grad: Math.PI / 200, rad: 1, turn: 2 * Math.PI });
    const length = read({ px: 1, cm: 96 / 2.54, mm: 9.6 / 2.54, q: 2.4 / 2.54, in: 96, pt: 4 / 3, pc: 16 });
    const skew = (x, y) => [1, Math.tan(y), 0, 0, Math.tan(x), 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1];
    // name: [least and most arguments, makes the matrix, belongs to 3D]
    const functions = {
      matrix: [6, 6, (v) => _mxFlat(v.map(num))], matrix3d: [16, 16, (v) => v.map(num), true],
      translate: [1, 2, (v) => _mxShift(length(v[0]), v[1] ? length(v[1]) : 0, 0)], translatex: [1, 1, (v) => _mxShift(length(v[0]), 0, 0)],
      translatey: [1, 1, (v) => _mxShift(0, length(v[0]), 0)], translatez: [1, 1, (v) => _mxShift(0, 0, length(v[0])), true],
      translate3d: [3, 3, (v) => _mxShift(...v.map(length)), true],
      scale: [1, 2, (v) => _mxScale(part(v[0]), part(v[1] ?? v[0]), 1)], scalex: [1, 1, (v) => _mxScale(part(v[0]), 1, 1)], scaley: [1, 1, (v) => _mxScale(1, part(v[0]), 1)],
      scalez: [1, 1, (v) => _mxScale(1, 1, part(v[0])), true], scale3d: [3, 3, (v) => _mxScale(...v.map(part)), true],
      rotate: [1, 1, (v) => _mxAxis(0, 0, 1, angle(v[0]))], rotatez: [1, 1, (v) => _mxAxis(0, 0, 1, angle(v[0]))],
      rotatex: [1, 1, (v) => _mxAxis(1, 0, 0, angle(v[0])), true], rotatey: [1, 1, (v) => _mxAxis(0, 1, 0, angle(v[0])), true],
      rotate3d: [4, 4, (v) => _mxAxis(num(v[0]), num(v[1]), num(v[2]), angle(v[3])) || _mxShift(0, 0, 0), true],
      skew: [1, 2, (v) => skew(angle(v[0]), v[1] ? angle(v[1]) : 0)], skewx: [1, 1, (v) => skew(angle(v[0]), 0)], skewy: [1, 1, (v) => skew(0, angle(v[0]))],
      perspective: [1, 1, (v) => { const p = _mxShift(0, 0, 0); if (v[0] !== 'none') p[11] = -1 / Math.max(1, length(v[0])); return p; }, true]
    };
    const next = /\s*([a-z0-9]+)\(([^()]*)\)/y;
    while (next.lastIndex < css.length) {
      const at = next.exec(css), fn = at && Object.hasOwn(functions, at[1]) ? functions[at[1]] : null;
      if (!fn) fail();
      const v = at[2].split(',').map((s) => s.trim());
      if (v.length < fn[0] || v.length > fn[1] || v.includes('')) fail();
      m = _mxMul(m, fn[2](v));
      flat = flat && !fn[3];
    }
    return [m, flat];
  }
  function _mxInverse(m) {
    const minor = (r, c) => {
      const v = [];
      for (let i = 0; i < 16; i++) if (i >> 2 !== c && (i & 3) !== r) v.push(m[i]);
      return v[0] * (v[4] * v[8] - v[5] * v[7]) - v[3] * (v[1] * v[8] - v[2] * v[7]) + v[6] * (v[1] * v[5] - v[2] * v[4]);
    };
    const signed = (r, c) => (r + c & 1 ? -1 : 1) * minor(r, c);
    const det = m[0] * signed(0, 0) + m[1] * signed(1, 0) + m[2] * signed(2, 0) + m[3] * signed(3, 0);
    return det && isFinite(det) ? m.map((_, i) => signed(i >> 2, i & 3) / det + 0) : null;
  }
  class DOMMatrix extends DOMMatrixReadOnly {
    multiplySelf(o) { const [m, flat] = _mxInit(o); return _mxSet(this, _mxMul(_mxOf(this), m), this.is2D && flat); }
    preMultiplySelf(o) { const [m, flat] = _mxInit(o); return _mxSet(this, _mxMul(m, _mxOf(this)), this.is2D && flat); }
    translateSelf(x = 0, y = 0, z = 0) { return _mxSet(this, _mxMul(_mxOf(this), _mxShift(+x, +y, +z)), this.is2D && !+z); }
    scaleSelf(x = 1, y = x, z = 1, ox = 0, oy = 0, oz = 0) {
      this.translateSelf(ox, oy, oz);
      _mxSet(this, _mxMul(_mxOf(this), _mxScale(+x, +y, +z)), this.is2D && +z === 1);
      return this.translateSelf(-ox, -oy, -oz);
    }
    scale3dSelf(s = 1, ox = 0, oy = 0, oz = 0) { return this.scaleSelf(s, s, s, ox, oy, oz); }
    rotateSelf(x = 0, y, z) {
      if (y === undefined && z === undefined) { z = x; x = 0; }
      x = +x; y = +(y ?? 0); z = +(z ?? 0);
      let m = _mxMul(_mxOf(this), _mxAxis(0, 0, 1, z * _rad));
      if (y) m = _mxMul(m, _mxAxis(0, 1, 0, y * _rad));
      if (x) m = _mxMul(m, _mxAxis(1, 0, 0, x * _rad));
      return _mxSet(this, m, this.is2D && !x && !y);
    }
    rotateFromVectorSelf(x = 0, y = 0) { return this.rotateSelf(Math.atan2(y, x) / _rad); }
    rotateAxisAngleSelf(x = 0, y = 0, z = 0, angle = 0) {
      const r = _mxAxis(+x, +y, +z, angle * _rad);
      return r ? _mxSet(this, _mxMul(_mxOf(this), r), this.is2D && !+x && !+y) : this;
    }
    skewXSelf(x = 0) { return this.multiplySelf({ c: Math.tan(x * _rad) }); }
    skewYSelf(y = 0) { return this.multiplySelf({ b: Math.tan(y * _rad) }); }
    invertSelf() { const m = _mxInverse(_mxOf(this)); return m ? _mxSet(this, m, this.is2D) : _mxSet(this, Array(16).fill(NaN), false); }
    setMatrixValue(text) { return _mxSet(this, ..._mxParse(String(text))); }
  }
  for (const k in _mxNames) {
    const i = _mxNames[k], get = function() { return _mxOf(this)[i]; };
    Object.defineProperty(DOMMatrixReadOnly.prototype, k, { get, enumerable: true, configurable: true });
    Object.defineProperty(DOMMatrix.prototype, k, {
      get, set(v) { const m = _mxOf(this); m[i] = +v; _mxSet(this, m, this.is2D && _mxIs2D(m)); }, enumerable: true, configurable: true
    });
  }
  for (const name of ['multiply', 'translate', 'scale', 'scale3d', 'rotate', 'rotateFromVector', 'rotateAxisAngle', 'skewX', 'skewY'])
    Object.defineProperty(DOMMatrixReadOnly.prototype, name, { value: { [name](...v) { return DOMMatrix.fromMatrix(this)[name + 'Self'](...v); } }[name], writable: true, configurable: true });
  Object.defineProperty(DOMMatrixReadOnly.prototype, 'inverse', { value: function inverse() { return DOMMatrix.fromMatrix(this).invertSelf(); }, writable: true, configurable: true });

  class DOMQuad {
    constructor(p1, p2, p3, p4) { [this._p1, this._p2, this._p3, this._p4] = [p1, p2, p3, p4].map((p) => DOMPoint.fromPoint(p)); }
    get p1() { return this._p1; }
    get p2() { return this._p2; }
    get p3() { return this._p3; }
    get p4() { return this._p4; }
    static fromRect(r) {
      const x = +(r?.x ?? 0), y = +(r?.y ?? 0), w = +(r?.width ?? 0), h = +(r?.height ?? 0);
      return new DOMQuad({ x, y }, { x: x + w, y }, { x: x + w, y: y + h }, { x, y: y + h });
    }
    static fromQuad(q) { return new DOMQuad(q?.p1, q?.p2, q?.p3, q?.p4); }
    getBounds() {
      const all = [this.p1, this.p2, this.p3, this.p4], xs = all.map((p) => p.x), ys = all.map((p) => p.y), x = Math.min(...xs), y = Math.min(...ys);
      return new DOMRect(x, y, Math.max(...xs) - x, Math.max(...ys) - y);
    }
    toJSON() { return { p1: this.p1, p2: this.p2, p3: this.p3, p4: this.p4 }; }
  }
  G.DOMPointReadOnly = DOMPointReadOnly; G.DOMPoint = G.SVGPoint = DOMPoint; G.DOMQuad = DOMQuad;
  G.DOMMatrixReadOnly = DOMMatrixReadOnly; G.DOMMatrix = G.WebKitCSSMatrix = G.SVGMatrix = DOMMatrix;
)JS"
