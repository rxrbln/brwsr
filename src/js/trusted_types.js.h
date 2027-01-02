// Trusted Types: policies and the values that they make. A document can not demand them yet
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
// A part of its own, loaded on first use; see regLazy() in js_engine.cc

R"JS(
(function(G, _H) {
  'use strict';
  const kinds = ['HTML', 'Script', 'ScriptURL'], texts = Object.fromEntries(kinds.map((k) => [k, new WeakMap()])); // value -> its text, for all windows
  _H.__brwsr_trusted_script = (v) => texts.Script.get(v); // for eval()
  const html = 'http://www.w3.org/1999/xhtml', svg = 'http://www.w3.org/2000/svg', xlink = 'http://www.w3.org/1999/xlink';
  const attributes = { 'iframe srcdoc': 'TrustedHTML', 'script src': 'TrustedScriptURL', 'embed src': 'TrustedScriptURL', 'object data': 'TrustedScriptURL', 'object codebase': 'TrustedScriptURL' };
  const properties = { 'iframe srcdoc': 'TrustedHTML', 'script innerText': 'TrustedScript', 'script src': 'TrustedScriptURL', 'script text': 'TrustedScript', 'script textContent': 'TrustedScript',
    'embed src': 'TrustedScriptURL', 'object data': 'TrustedScriptURL', 'object codeBase': 'TrustedScriptURL', '* innerHTML': 'TrustedHTML', '* outerHTML': 'TrustedHTML' };

  _H.__brwsr_per_window((W, own) => {
    const TypeError = (own || G).TypeError, secret = {};
    const illegal = (name, given) => { if (given !== secret) throw new TypeError("Failed to construct '" + name + "': Illegal constructor"); };
    const tag = (C, name) => {
      Object.defineProperty(C, 'name', { value: name, configurable: true });
      Object.defineProperty(C.prototype, Symbol.toStringTag, { value: name, configurable: true });
      for (const k of Object.getOwnPropertyNames(C.prototype)) if (k !== 'constructor') Object.defineProperty(C.prototype, k, { enumerable: true });
      W[name] = C;
    };
    const make = {};
    for (const kind of kinds) {
      const name = 'Trusted' + kind, all = texts[kind];
      const textOf = (v) => { const t = all.get(v); if (t === undefined) throw new TypeError('Illegal invocation'); return t; };
      const C = class {
        constructor(...given) { illegal(name, given[0]); }
        toString() { return textOf(this); }
        toJSON() { return textOf(this); }
      };
      tag(C, name);
      make[kind] = (text) => { const v = Object.freeze(new C(secret)); all.set(v, text); return v; };
    }

    const policies = new WeakMap(); // { name, and a function for each kind }
    class TrustedTypePolicy {
      constructor(...given) { illegal('TrustedTypePolicy', given[0]); }
      get name() { const p = policies.get(this); if (!p) throw new TypeError('Illegal invocation'); return p.name; }
    }
    for (const kind of kinds) {
      const name = 'create' + kind, run = { [name](input, ...rest) {
        const where = "Failed to execute '" + name + "' on 'TrustedTypePolicy': ", p = policies.get(this);
        if (!p) throw new TypeError('Illegal invocation');
        if (!arguments.length) throw new TypeError(where + '1 argument required, but only 0 present.');
        const text = `${input}`;
        if (!p[kind]) throw new TypeError(where + "Policy " + p.name + "'s TrustedTypePolicyOptions did not specify a '" + name + "' member.");
        const out = Reflect.apply(p[kind], undefined, [text, ...rest]);
        return make[kind](out === null || out === undefined ? '' : `${out}`);
      } }[name];
      Object.defineProperty(TrustedTypePolicy.prototype, name, { value: run, writable: true, enumerable: true, configurable: true });
    }
    tag(TrustedTypePolicy, 'TrustedTypePolicy');

    let standard = null;
    const emptyHTML = make.HTML(''), emptyScript = make.Script('');
    const check = (that, name, args, least) => {
      if (that !== factory) throw new TypeError('Illegal invocation');
      if (args.length < least) throw new TypeError("Failed to execute '" + name + "' on 'TrustedTypePolicyFactory': " + least + (least > 1 ? ' arguments' : ' argument') + ' required, but only ' + args.length + ' present.');
    };
    class TrustedTypePolicyFactory {
      constructor(...given) { illegal('TrustedTypePolicyFactory', given[0]); }
      createPolicy(name, options = undefined) {
        check(this, 'createPolicy', arguments, 1);
        const where = "Failed to execute 'createPolicy' on 'TrustedTypePolicyFactory': ";
        name = `${name}`;
        if (options === null || options === undefined) options = {};
        if (typeof options !== 'object' && typeof options !== 'function') throw new TypeError(where + "The provided value is not of type 'TrustedTypePolicyOptions'.");
        const p = { name };
        for (const kind of kinds) {
          const fn = options['create' + kind];
          if (fn !== undefined && typeof fn !== 'function') throw new TypeError(where + "Failed to read the 'create" + kind + "' property from 'TrustedTypePolicyOptions': The given value is not a function.");
          p[kind] = fn;
        }
        if (name === 'default' && standard) throw new TypeError(where + 'Policy with name "default" already exists.');
        const policy = Object.freeze(new TrustedTypePolicy(secret));
        policies.set(policy, p);
        if (name === 'default') standard = policy;
        return policy;
      }
      isHTML(value) { check(this, 'isHTML', arguments, 1); return texts.HTML.has(value); }
      isScript(value) { check(this, 'isScript', arguments, 1); return texts.Script.has(value); }
      isScriptURL(value) { check(this, 'isScriptURL', arguments, 1); return texts.ScriptURL.has(value); }
      get emptyHTML() { check(this, '', '', 0); return emptyHTML; }
      get emptyScript() { check(this, '', '', 0); return emptyScript; }
      get defaultPolicy() { check(this, '', '', 0); return standard; }
      getAttributeType(tagName, attribute, elementNs = '', attrNs = '') {
        check(this, 'getAttributeType', arguments, 2);
        const element = `${tagName}`.toLowerCase(), name = `${attribute}`.toLowerCase(), ns = elementNs === null || elementNs === '' ? html : `${elementNs}`, space = attrNs === null ? '' : `${attrNs}`;
        if (!space && name.startsWith('on') && name in G.HTMLElement.prototype) return 'TrustedScript';
        if (ns === svg && element === 'script' && name === 'href' && (space === '' || space === xlink)) return 'TrustedScriptURL';
        const key = element + ' ' + name;
        return ns === html && !space && Object.hasOwn(attributes, key) ? attributes[key] : null;
      }
      getPropertyType(tagName, property, elementNs = '') {
        check(this, 'getPropertyType', arguments, 2);
        const ns = elementNs === null || elementNs === '' ? html : `${elementNs}`, all = '* ' + property, key = `${tagName}`.toLowerCase() + ' ' + property;
        return Object.hasOwn(properties, all) ? properties[all] : ns === html && Object.hasOwn(properties, key) ? properties[key] : null;
      }
    }
    tag(TrustedTypePolicyFactory, 'TrustedTypePolicyFactory');
    const factory = W.trustedTypes = new TrustedTypePolicyFactory(secret);
  });
})(globalThis, this);
)JS"
