// Properties of <iframe> that reflect an attribute; without them a frame that a script restricts is not restricted
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
// Part of kWebApiPrelude in js_engine.cc

R"JS(
  // --- DOMTokenList over any attribute (DOM 7.1) ---
  class AttributeTokens extends G.DOMTokenList {
    #element; #name; #supported;
    constructor(element, name, supported) {
      super();
      this.#element = element; this.#name = name; this.#supported = supported;
    }
    #read() { return [...new Set(this.value.split(/[\t\n\f\r ]+/).filter(Boolean))]; }
    #write(tokens) {
      if (tokens.length || this.#element.hasAttribute(this.#name)) this.#element.setAttribute(this.#name, tokens.join(' '));
    }
    #check(tokens) {
      const list = tokens.map(String);
      if (list.includes('')) throw new G.DOMException('The token provided must not be empty.', 'SyntaxError');
      const bad = list.find(t => /[\t\n\f\r ]/.test(t));
      if (bad !== undefined) throw new G.DOMException("The token provided ('" + bad + "') contains HTML space characters, which are not valid in tokens.", 'InvalidCharacterError');
      return list;
    }
    get value() { return this.#element.getAttribute(this.#name) || ''; }
    set value(v) { this.#element.setAttribute(this.#name, String(v)); }
    get length() { return this.#read().length; }
    item(index) { return this.#read()[index >>> 0] ?? null; }
    contains(token) { return this.#read().includes(String(token)); }
    add(...tokens) { this.#write([...new Set([...this.#read(), ...this.#check(tokens)])]); }
    remove(...tokens) {
      const gone = this.#check(tokens);
      this.#write(this.#read().filter(t => !gone.includes(t)));
    }
    toggle(token, force) {
      const [name] = this.#check([token]), has = this.contains(name);
      if (has && !force) this.remove(name);
      else if (!has && (force === undefined || force)) this.add(name);
      else return has;
      return !has;
    }
    replace(token, by) {
      const [from, to] = this.#check([token, by]), tokens = this.#read(), at = tokens.indexOf(from);
      if (at < 0) return false;
      tokens[at] = to;
      this.#write([...new Set(tokens)]);
      return true;
    }
    supports(token) { return this.#supported.includes(String(token).toLowerCase()); }
    forEach(fn, self) { this.#read().forEach((t, i) => fn.call(self, t, i, this)); }
    keys() { return this.#read().keys(); }
    values() { return this.#read().values(); }
    entries() { return this.#read().entries(); }
    [Symbol.iterator]() { return this.values(); }
    toString() { return this.value; }
  }
  const _sandboxTokens = ['allow-downloads', 'allow-forms', 'allow-modals', 'allow-popups', 'allow-popups-to-escape-sandbox',
    'allow-same-origin', 'allow-scripts', 'allow-top-navigation', 'allow-top-navigation-by-user-activation'];
  const _sandboxLists = new WeakMap();
  const _reflected = (name, known, other) => ({
    get() {
      const v = (_getAttribute(this, name) || '').toLowerCase();
      return known.includes(v) ? v : other;
    },
    set(v) { _setAttribute(this, name, String(v)); }, enumerable: true, configurable: true
  });
  Object.defineProperties(G.HTMLIFrameElement.prototype, {
    sandbox: {
      get() {
        let list = _sandboxLists.get(this);
        if (!list) {
          const tokens = new AttributeTokens(this, 'sandbox', _sandboxTokens);
          list = new Proxy(tokens, {
            get(t, prop) {
              if (typeof prop === 'string' && /^(0|[1-9]\d*)$/.test(prop)) return t.item(+prop) ?? undefined;
              const v = Reflect.get(t, prop, t);
              return typeof v === 'function' && prop !== 'constructor' ? (...args) => v.apply(t, args) : v;
            },
            set(t, prop, v) { return Reflect.set(t, prop, v, t); }
          });
          _sandboxLists.set(this, list);
        }
        return list;
      },
      set(v) { _setAttribute(this, 'sandbox', String(v)); }, enumerable: true, configurable: true
    },
    referrerPolicy: _reflected('referrerpolicy', ['no-referrer', 'no-referrer-when-downgrade', 'same-origin', 'origin', 'strict-origin',
      'origin-when-cross-origin', 'strict-origin-when-cross-origin', 'unsafe-url'], ''),
    loading: _reflected('loading', ['lazy'], 'eager'),
    allowFullscreen: {
      get() { return _hasAttribute(this, 'allowfullscreen'); },
      set(v) { if (v) _setAttribute(this, 'allowfullscreen', ''); else _removeAttribute(this, 'allowfullscreen'); }, enumerable: true, configurable: true
    }
  });
)JS"
