// Cookie Store API: cookieStore, CookieStore, CookieChangeEvent
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
// A part of its own, loaded on first use; see regLazy() in js_engine.cc

R"JS(
(function(G, _H) {
  'use strict';
  const _own = _H.__brwsr_own_event, dispatch = _H.__brwsr_dispatch, _sys = _H.__brwsr_sys;
  const read = (own) => _H.__brwsr_in_document(own, () => {
    const all = _H.__brwsr_cookie_list(), out = [];
    for (let i = 0; i < all.length; i += 7)
      out.push({ domain: all[i + 2], expires: all[i + 4], name: all[i], partitioned: false, path: all[i + 3], sameSite: all[i + 5], secure: all[i + 6], value: all[i + 1] });
    return out;
  });
  const watched = new Set(); // what looks for changes, one for each window that has used its cookieStore
  _H.__brwsr_cookies_changed = () => { for (const look of watched) look(); };

  _H.__brwsr_per_window((W, own) => {
    const TypeError = (own || G).TypeError, Promise = (own || G).Promise, secret = {};
    const location = () => (own || G).document.URL;
    const text = (v) => `${v}`.toWellFormed();
    // Calls `run` when the arguments are right; every fault rejects the promise
    const method = (name, least, run) => ({ [name](...a) {
      const where = "Failed to execute '" + name + "' on 'CookieStore': ";
      try {
        if (this !== store) throw new TypeError(where + 'Illegal invocation');
        if (a.length < least) throw new TypeError(where + least + ' argument required, but only ' + a.length + ' present.');
        const out = run(where, a);
        return new Promise((resolve) => _sys.setTimeout(() => resolve(out)));
      } catch (e) { return Promise.reject(e); }
    } })[name];
    const isObject = (v) => (typeof v === 'object' && v !== null) || typeof v === 'function';
    const trim = (v) => v.replace(/^[\t ]+|[\t ]+$/g, '');
    const filter = (where, a, needed) => {
      let name, url;
      if (a.length && !isObject(a[0]) && a[0] !== undefined && a[0] !== null) name = text(a[0]);
      else if (isObject(a[0])) {
        if (a[0].name !== undefined) name = text(a[0].name);
        if (a[0].url !== undefined) url = text(a[0].url);
      }
      if (needed && name === undefined && url === undefined) throw new TypeError(where + 'CookieStoreGetOptions must not be empty');
      if (url !== undefined) {
        const here = location(), plain = (u) => u.replace(/#.*$/s, '');
        let to;
        try { to = new G.URL(url, here).href; } catch (_) { throw new TypeError(where + "Invalid URL '" + url + "'"); }
        if (plain(to) !== plain(here)) throw new TypeError(where + 'URL must match the document URL');
      }
      if (name !== undefined) name = trim(name);
      return read(own).filter((c) => name === undefined || c.name === name);
    };
    const write = (where, c) => {
      const name = trim(c.name), value = trim(c.value), { domain, path } = c, host = new G.URL(location()).hostname.toLowerCase(), bytes = (s) => unescape(encodeURIComponent(s)).length;
      const bad = (s) => { throw new TypeError(where + s); };
      if (/[;\0-\x08\x0A-\x1F\x7F]/.test(name + value + path + (domain || ''))) bad('Cookie was malformed and could not be stored, due to problem(s) while parsing.');
      if (name.includes('=')) bad("Cookie name cannot contain '='");
      if (!name) {
        if (value.includes('=')) bad("Cookie value cannot contain '=' if the name is empty");
        if (!value && !c.gone) bad('Cookie name and value both cannot be empty');
        if (/^__(?:host|secure)-/i.test(value)) bad('Cookie value cannot begin with the prefix of a name if the name is empty');
      }
      if (domain !== null) {
        if (domain[0] === '.') bad('Cookie domain cannot start with "."');
        const d = domain.toLowerCase();
        if (d !== host && !host.endsWith('.' + d)) bad('Cookie domain must domain-match current host');
        if (/^__host-/i.test(name)) bad('Cookies with "__Host-" prefix cannot have a domain');
      }
      if (path && path[0] !== '/') bad('Cookie path must start with "/"');
      if (path && path !== '/' && /^__host-/i.test(name)) bad('Cookies with "__Host-" prefix cannot have a non-"/" path');
      if (bytes(name) + bytes(value) > 4096 || bytes(path) > 1024 || (domain && bytes(domain) > 1024)) bad('Cookie was malformed and could not be stored, due to problem(s) while parsing.');
      let line = name + '=' + value + '; path=' + (path || '/') + '; secure; samesite=' + c.sameSite;
      if (domain !== null && domain) line += '; domain=' + domain;
      if (c.partitioned) line += '; partitioned';
      if (c.gone) line += '; max-age=0';
      else if (c.expires !== null) line += '; expires=' + new Date(Math.min(c.expires, 8.64e15)).toUTCString();
      _H.__brwsr_in_document(own, () => _H.__brwsr_cookie_set(line, ''));
      _H.__brwsr_cookies_changed();
    };
    const member = (where, type, v, key, otherwise, convert = text) => {
      const given = v[key];
      if (given !== undefined) return convert(given);
      if (otherwise === undefined) throw new TypeError(where + "Failed to read the '" + key + "' property from '" + type + "': Required member is undefined.");
      return otherwise;
    };
    const textOrNull = (v) => v === null ? null : text(v);
    const sites = ['strict', 'lax', 'none'];

    class CookieStore extends G.EventTarget {
      constructor(...given) {
        if (given[0] !== secret) throw new TypeError("Failed to construct 'CookieStore': Illegal constructor");
        super();
      }
    }
    const methods = {
      get: method('get', 0, (where, a) => filter(where, a, true)[0] || null),
      getAll: method('getAll', 0, (where, a) => filter(where, a, false)),
      set: method('set', 1, (where, a) => {
        if (a.length > 1) return write(where, { name: text(a[0]), value: text(a[1]), domain: null, path: '/', expires: null, sameSite: 'strict' });
        const v = a[0], type = 'CookieInit';
        if (!isObject(v)) throw new TypeError(where + "The provided value is not of type 'CookieInit'.");
        return write(where, {
          domain: member(where, type, v, 'domain', null, textOrNull),
          expires: member(where, type, v, 'expires', null, (x) => { if (x === null) return null; const n = Number(x); if (!Number.isFinite(n)) throw new TypeError(where + 'The provided double value is non-finite.'); return n; }),
          name: member(where, type, v, 'name'), partitioned: !!v.partitioned, path: member(where, type, v, 'path', '/'),
          sameSite: member(where, type, v, 'sameSite', 'strict', (x) => {
            const s = `${x}`;
            if (!sites.includes(s)) throw new TypeError(where + "Failed to read the 'sameSite' property from 'CookieInit': The provided value '" + s + "' is not a valid enum value of type CookieSameSite.");
            return s;
          }),
          value: member(where, type, v, 'value')
        });
      }),
      delete: method('delete', 1, (where, a) => {
        const v = isObject(a[0]) ? a[0] : { name: a[0] === undefined || a[0] === null ? `${a[0]}` : a[0] }, type = 'CookieStoreDeleteOptions';
        write(where, { domain: member(where, type, v, 'domain', null, textOrNull), name: member(where, type, v, 'name'), partitioned: !!v.partitioned, path: member(where, type, v, 'path', '/'), value: '', expires: null, sameSite: 'strict', gone: true });
      })
    };
    for (const name of Object.keys(methods)) {
      Object.defineProperty(methods[name], 'length', { value: name === 'set' || name === 'delete' ? 1 : 0, configurable: true });
      Object.defineProperty(CookieStore.prototype, name, { value: methods[name], writable: true, enumerable: true, configurable: true });
    }
    _H.__brwsr_handler_attributes(CookieStore.prototype, ['change']);
    const list = (v) => Object.freeze(Array.from(v));
    _H.__brwsr_event_class('CookieChangeEvent', { changed: [Object.freeze([]), list], deleted: [Object.freeze([]), list] }, W);
    W.CookieStore = CookieStore;
    const store = W.cookieStore = new CookieStore(secret), Change = W.CookieChangeEvent;

    // Changes of this window since the last look, each look with its own event
    const key = (c) => c.name + '\n' + c.path + '\n' + (c.domain || '');
    let known = new Map(read(own).map((c) => [key(c), c]));
    watched.add(() => {
      const now = new Map(read(own).map((c) => [key(c), c])), changed = [], deleted = [];
      for (const [k, c] of now) { const was = known.get(k); if (!was || Object.keys(c).some((m) => c[m] !== was[m])) changed.push(c); }
      for (const [k, c] of known) if (!now.has(k)) deleted.push({ domain: c.domain, name: c.name, partitioned: c.partitioned, path: c.path, sameSite: c.sameSite, secure: c.secure });
      known = now;
      if (changed.length || deleted.length) _sys.setTimeout(() => dispatch.call(store, _own('CookieChangeEvent', 'change', { changed, deleted }, Change)));
    });
  });
})(globalThis, this);
)JS"
