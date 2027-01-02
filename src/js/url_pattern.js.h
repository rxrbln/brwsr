// URL Pattern: URLPattern with its constructor strings, pattern strings and regular expressions
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
// A part of its own, loaded on first use; see regLazy() in js_engine.cc

R"JS(
(function(G, _H) {
  'use strict';
  _H.__brwsr_per_window((W, own) => {
  const TypeError = (own || G).TypeError;
  const URL = G.URL, parts = ['protocol', 'username', 'password', 'hostname', 'port', 'pathname', 'search', 'hash'];
  const special = { http: '80', https: '443', ws: '80', wss: '443', ftp: '21', file: '' }, isSpecial = (scheme) => Object.hasOwn(special, scheme);
  const wrong = (text) => { throw new TypeError(text); };

  // --- Tokens (2.1) ---
  const isName = (c, first) => (first ? /^[$_\p{ID_Start}]$/u : /^[$_\u200C\u200D\p{ID_Continue}]$/u).test(c);
  const tokenize = (input, lenient) => {
    const chars = Array.from(input), out = [];
    const bad = (from, to) => lenient ? out.push({ type: 'invalid-char', index: from, value: chars.slice(from, to).join('') }) : wrong("Invalid character in the pattern '" + input + "' at " + from + '.');
    for (let i = 0; i < chars.length;) {
      const c = chars[i], simple = c === '*' ? 'asterisk' : c === '+' || c === '?' ? 'other-modifier' : c === '{' ? 'open' : c === '}' ? 'close' : '';
      let to = i + 1;
      if (simple) out.push({ type: simple, index: i, value: c });
      else if (c === '\\') {
        if (to === chars.length) bad(i, to);
        else out.push({ type: 'escaped-char', index: i, value: chars[to++] });
      } else if (c === ':') {
        while (to < chars.length && isName(chars[to], to === i + 1)) to++;
        if (to === i + 1) bad(i, to);
        else out.push({ type: 'name', index: i, value: chars.slice(i + 1, to).join('') });
      } else if (c === '(') {
        let depth = 1, at = to, fault = false;
        while (at < chars.length) {
          const r = chars[at];
          if (r > '\x7F' || (at === to && r === '?')) { fault = true; break; }
          if (r === '\\') {
            if (at + 1 === chars.length || chars[at + 1] > '\x7F') { fault = true; break; }
            at += 2;
            continue;
          }
          if (r === ')') { if (!--depth) { at++; break; } }
          else if (r === '(') {
            depth++;
            if (chars[at + 1] !== '?') { fault = true; break; }
          }
          at++;
        }
        if (fault || depth || at === to + 1) bad(i, to);
        else { out.push({ type: 'regexp', index: i, value: chars.slice(to, at - 1).join('') }); to = at; }
      } else out.push({ type: 'char', index: i, value: c });
      i = to;
    }
    out.push({ type: 'end', index: chars.length, value: '' });
    out.chars = chars;
    return out;
  };

  // --- Parts of a pattern (2.2) ---
  const escapeRegExp = (s) => s.replace(/[.+*?^${}()[\]|/\\]/g, '\\$&'), escapePattern = (s) => s.replace(/[+*?:{}()\\]/g, '\\$&');
  const wildcardOf = (o) => '[^' + escapeRegExp(o.delimiter) + ']+?';
  // [{ type: fixed | regexp | segment | full, value, modifier, name, prefix, suffix }]
  const parsePattern = (input, o, encode) => {
    const tokens = tokenize(input, false), out = [], names = new Set(), segment = wildcardOf(o);
    let i = 0, fixed = '', number = 0;
    const take = (...types) => types.includes(tokens[i].type) ? tokens[i++] : null;
    const need = (type) => take(type) || wrong("The pattern '" + input + "' has '" + tokens[i].value + "' where " + (type === 'end' ? 'it should end' : "'}' should be") + '.');
    const takeRegExp = (name) => take('regexp') || (name ? null : take('asterisk'));
    const takeModifier = () => { const t = take('other-modifier', 'asterisk'); return t ? t.value : ''; };
    const takeText = () => { let s = ''; for (let t; (t = take('char', 'escaped-char'));) s += t.value; return s; };
    const flush = () => { if (fixed) out.push({ type: 'fixed', value: encode(fixed), modifier: '', name: '', prefix: '', suffix: '' }); fixed = ''; };
    const add = (prefix, name, regexp, suffix, modifier) => {
      if (!name && !regexp && !modifier) { fixed += prefix; return; }
      flush();
      if (!name && !regexp) { if (prefix) out.push({ type: 'fixed', value: encode(prefix), modifier, name: '', prefix: '', suffix: '' }); return; }
      let value = !regexp ? segment : regexp.type === 'asterisk' ? '.*' : regexp.value, type = 'regexp';
      if (value === segment) { type = 'segment'; value = ''; } else if (value === '.*') { type = 'full'; value = ''; }
      const key = name ? name.value : String(number++);
      if (names.has(key)) wrong("The pattern '" + input + "' has the name '" + key + "' twice.");
      names.add(key);
      out.push({ type, value, modifier, name: key, prefix: encode(prefix), suffix: encode(suffix) });
    };
    while (i < tokens.length) {
      const char = take('char'), name = take('name'), regexp = takeRegExp(name);
      if (name || regexp) {
        let prefix = char ? char.value : '';
        if (prefix && prefix !== o.prefix) { fixed += prefix; prefix = ''; }
        flush();
        add(prefix, name, regexp, '', takeModifier());
        continue;
      }
      const text = char || take('escaped-char');
      if (text) { fixed += text.value; continue; }
      if (take('open')) {
        const prefix = takeText(), name = take('name'), regexp = takeRegExp(name), suffix = takeText();
        need('close');
        add(prefix, name, regexp, suffix, takeModifier());
        continue;
      }
      flush();
      need('end');
    }
    return out;
  };
  const regExpOf = (list, o, ignoreCase) => {
    let s = '^';
    for (const p of list) {
      const { modifier: m } = p;
      if (p.type === 'fixed') { s += m ? '(?:' + escapeRegExp(p.value) + ')' + m : escapeRegExp(p.value); continue; }
      const value = p.type === 'segment' ? wildcardOf(o) : p.type === 'full' ? '.*' : p.value, before = escapeRegExp(p.prefix), after = escapeRegExp(p.suffix), once = m === '' || m === '?';
      if (!p.prefix && !p.suffix) s += once ? '(' + value + ')' + m : '((?:' + value + ')' + m + ')';
      else if (once) s += '(?:' + before + '(' + value + ')' + after + ')' + m;
      else s += '(?:' + before + '((?:' + value + ')(?:' + after + before + '(?:' + value + '))*)' + after + ')' + (m === '*' ? '?' : '');
    }
    try { return new RegExp(s + '$', ignoreCase ? 'vi' : 'v'); } catch (e) { return wrong('The regular expression of the pattern is not valid: ' + e.message); }
  };
  const stringOf = (list, o) => {
    let s = '';
    list.forEach((p, i) => {
      if (p.type === 'fixed') { s += p.modifier ? '{' + escapePattern(p.value) + '}' + p.modifier : escapePattern(p.value); return; }
      const before = list[i - 1], after = list[i + 1], named = !/^[0-9]/.test(p.name);
      let group = p.suffix !== '' || (p.prefix !== '' && p.prefix !== o.prefix);
      if (!group && named && p.type === 'segment' && !p.modifier && after && !after.prefix && !after.suffix)
        group = after.type === 'fixed' ? isName(Array.from(after.value)[0], false) : /^[0-9]/.test(after.name);
      if (!group && !p.prefix && before && before.type === 'fixed' && o.prefix && before.value.endsWith(o.prefix)) group = true;
      if (group) s += '{';
      s += escapePattern(p.prefix);
      if (named) s += ':' + p.name;
      if (p.type === 'regexp') s += '(' + p.value + ')';
      else if (p.type === 'segment') { if (!named) s += '(' + wildcardOf(o) + ')'; }
      else s += !named && (!before || before.type === 'fixed' || before.modifier || group || p.prefix) ? '*' : '(.*)';
      if (p.type === 'segment' && named && p.suffix && isName(Array.from(p.suffix)[0], false)) s += '\\';
      s += escapePattern(p.suffix);
      if (group) s += '}';
      s += p.modifier;
    });
    return s;
  };

  // --- Canonical values (3) ---
  const dummy = (scheme = 'https') => new URL(scheme + '://dummy.invalid/');
  const canonical = {
    protocol(v) {
      if (!v) return v;
      try { return new URL(v + '://dummy.invalid/').protocol.slice(0, -1); } catch (_) { return wrong("Invalid protocol '" + v + "'."); }
    },
    username(v) { const u = dummy(); u.username = v; return u.username; },
    password(v) { const u = dummy(); u.password = v; return u.password; },
    hostname(v) {
      if (!v) return v;
      const u = dummy();
      if (/[/?#\\@]/.test(v)) wrong("Invalid hostname '" + v + "'.");
      u.hostname = v;
      if (u.hostname === 'dummy.invalid' && v !== 'dummy.invalid') wrong("Invalid hostname '" + v + "'.");
      return u.hostname;
    },
    address(v) { return /^[0-9A-Fa-f[\]:]*$/.test(v) ? v.toLowerCase() : wrong("Invalid hostname '" + v + "'."); },
    port(v, scheme) {
      if (!v) return v;
      if (!/^[0-9]+$/.test(v) || Number(v) > 65535) wrong("Invalid port '" + v + "'.");
      const port = String(Number(v));
      return scheme !== undefined && special[scheme] === port ? '' : port;
    },
    pathname(v) {
      if (!v) return v;
      const u = dummy(), rooted = v[0] === '/';
      u.pathname = rooted ? v : '/-' + v;
      return rooted ? u.pathname : u.pathname.slice(2);
    },
    opaque(v) {
      if (!v) return v;
      return v.replace(/[\0-\x1F\x7F-\u{10FFFF}]/gu, (c) => encodeURIComponent(c));
    },
    search(v) { if (!v) return v; const u = dummy(); u.search = v; return u.search.slice(1); },
    hash(v) { if (!v) return v; const u = dummy(); u.hash = v; return u.hash.slice(1); }
  };
  const isAddress = (v) => v.length > 1 && (v[0] === '[' || ((v[0] === '{' || v[0] === '\\') && v[1] === '['));
  const isOpaque = (u) => !u.host && u.pathname[0] !== '/';

  // --- URLPatternInit (1.5): `exact` for an address to match, without it the values are patterns ---
  const hasAny = (init, names) => names.some((n) => init[n] !== undefined);
  const processInit = (init, exact, given) => {
    const out = { ...given };
    let base = null;
    if (init.baseURL !== undefined) {
      try { base = new URL(init.baseURL); } catch (_) { wrong("Invalid baseURL '" + init.baseURL + "'."); }
      const from = exact ? (v) => v : escapePattern, order = ['protocol', 'hostname', 'port'];
      if (init.protocol === undefined) out.protocol = from(base.protocol.slice(0, -1));
      if (exact && !hasAny(init, [...order, 'username'])) out.username = from(base.username);
      if (exact && !hasAny(init, [...order, 'username', 'password'])) out.password = from(base.password);
      if (!hasAny(init, ['protocol', 'hostname'])) out.hostname = from(base.hostname);
      if (!hasAny(init, order)) out.port = base.port;
      if (!hasAny(init, [...order, 'pathname'])) out.pathname = from(base.pathname);
      if (!hasAny(init, [...order, 'pathname', 'search'])) out.search = from(base.search.slice(1));
      if (!hasAny(init, [...order, 'pathname', 'search', 'hash'])) out.hash = from(base.hash.slice(1));
    }
    if (init.protocol !== undefined) { const v = init.protocol.replace(/:$/, ''); out.protocol = exact ? canonical.protocol(v) : v; }
    for (const k of ['username', 'password', 'hostname']) if (init[k] !== undefined) out[k] = exact ? canonical[k](init[k]) : init[k];
    const scheme = out.protocol || '';
    if (init.port !== undefined) out.port = exact ? canonical.port(init.port, scheme) : init.port;
    if (init.pathname !== undefined) {
      let path = init.pathname;
      if (base && !isOpaque(base) && !(path[0] === '/' || (!exact && /^(?:\\|\{)\//.test(path)))) path = (exact ? base.pathname : escapePattern(base.pathname)).replace(/[^/]*$/, '') + path;
      out.pathname = !exact ? path : !scheme || isSpecial(scheme) ? canonical.pathname(path) : canonical.opaque(path);
    }
    if (init.search !== undefined) { const v = init.search.replace(/^\?/, ''); out.search = exact ? canonical.search(v) : v; }
    if (init.hash !== undefined) { const v = init.hash.replace(/^#/, ''); out.hash = exact ? canonical.hash(v) : v; }
    return out;
  };
  const toInit = (v, where) => {
    if (v === undefined || v === null) return {};
    if (typeof v !== 'object' && typeof v !== 'function') wrong(where + "The provided value is not of type 'URLPatternInit'.");
    const out = {};
    for (const k of ['baseURL', ...parts].sort()) { const s = v[k]; if (s !== undefined) out[k] = `${s}`.toWellFormed(); }
    return out;
  };

  // --- Components (1.4) ---
  const plain = { delimiter: '', prefix: '' }, host = { delimiter: '.', prefix: '' }, path = { delimiter: '/', prefix: '/' };
  const compile = (input, encode, o, ignoreCase) => {
    const list = parsePattern(input, o, (v) => v && encode(v));
    return { text: stringOf(list, o), regexp: regExpOf(list, o, ignoreCase), names: list.filter((p) => p.type !== 'fixed').map((p) => p.name), own: list.some((p) => p.type === 'regexp') };
  };
  const matchesSpecial = (protocol) => Object.keys(special).some((s) => protocol.regexp.test(s));

  // --- Constructor strings (1.6) ---
  const parseString = (input) => {
    const tokens = tokenize(input, true), { chars } = tokens, out = {};
    let i = 0, step = 1, start = 0, depth = 0, brackets = 0, known = false, state = 'init';
    const at = (k) => tokens[Math.min(k, tokens.length - 1)];
    const is = (k, value) => { const t = at(k); return t.value === value && (t.type === 'char' || t.type === 'escaped-char' || t.type === 'invalid-char'); };
    const text = () => chars.slice(at(start).index, tokens[i].index).join('');
    const isSearch = () => {
      if (is(i, '?')) return true;
      if (tokens[i].value !== '?') return false;
      return i === 0 || !['name', 'regexp', 'close', 'asterisk'].includes(tokens[i - 1].type);
    };
    const back = (next) => { i = start; step = 0; state = next; };
    const change = (next, skip) => {
      const order = ['protocol', 'authority', 'username', 'password', 'hostname', 'port', 'pathname', 'search', 'hash'], now = order.indexOf(state), to = order.indexOf(next);
      if (now >= 0 && state !== 'authority') out[state] = text();
      if (now >= 0 && next !== 'done') {
        if (now < 4 && to > 4 && out.hostname === undefined) out.hostname = '';
        if (now < 6 && to > 6 && out.pathname === undefined) out.pathname = known ? '/' : '';
        if (now < 7 && to === 8 && out.search === undefined) out.search = '';
      }
      state = next;
      i += skip;
      start = i;
      step = 0;
    };
    for (; i < tokens.length; i += step) {
      step = 1;
      const t = tokens[i];
      if (t.type === 'end') {
        if (state === 'init') {
          i = start; step = 0;
          if (is(i, '#')) change('hash', 1); else if (isSearch()) change('search', 1); else change('pathname', 0);
          continue;
        }
        if (state === 'authority') { back('hostname'); continue; }
        change('done', 0);
        break;
      }
      if (t.type === 'open') { depth++; continue; }
      if (depth) { if (t.type === 'close') depth--; else continue; }
      const toPath = () => is(i, '/') ? (change('pathname', 0), true) : toSearch(), toSearch = () => isSearch() ? (change('search', 1), true) : toHash(), toHash = () => is(i, '#') ? (change('hash', 1), true) : false;
      switch (state) {
        case 'init': if (is(i, ':')) back('protocol'); break;
        case 'protocol':
          if (!is(i, ':')) break;
          known = matchesSpecial(compile(text(), canonical.protocol, plain));
          if (is(i + 1, '/') && is(i + 2, '/')) change('authority', 3);
          else if (known) change('authority', 1);
          else change('pathname', 1);
          break;
        case 'authority':
          if (is(i, '@')) back('username');
          else if (is(i, '/') || isSearch() || is(i, '#')) back('hostname');
          break;
        case 'username': if (is(i, ':')) change('password', 1); else if (is(i, '@')) change('hostname', 1); break;
        case 'password': if (is(i, '@')) change('hostname', 1); break;
        case 'hostname':
          if (is(i, '[')) brackets++; else if (is(i, ']')) brackets--;
          else if (is(i, ':') && !brackets) change('port', 1); else toPath();
          break;
        case 'port': toPath(); break;
        case 'pathname': toSearch(); break;
        case 'search': toHash(); break;
      }
    }
    if (out.hostname !== undefined && out.port === undefined) out.port = '';
    return out;
  };

  const states = new WeakMap();
  const stateOf = (p) => states.get(p) || wrong('Illegal invocation');
  const match = (pattern, input, baseURL, where) => {
    const s = stateOf(pattern), inputs = [input], values = {};
    if (typeof input === 'string') {
      let u;
      try { u = new URL(input, baseURL); } catch (_) { return null; }
      if (baseURL !== undefined) inputs.push(baseURL);
      for (const k of parts) values[k] = u[k];
      values.protocol = values.protocol.slice(0, -1); values.search = values.search.slice(1); values.hash = values.hash.slice(1);
    } else {
      if (baseURL !== undefined) wrong(where + 'Invalid second argument baseURL provided with a URLPatternInit input. Use the URLPatternInit.baseURL property instead.');
      try { Object.assign(values, processInit(input, true, Object.fromEntries(parts.map((k) => [k, ''])))); } catch (_) { return null; }
    }
    const out = {};
    for (const k of parts) {
      const hit = s[k].regexp.exec(values[k]);
      if (!hit) return null;
      const groups = {};
      s[k].names.forEach((n, i) => { groups[n] = hit[i + 1]; });
      out[k] = { groups, input: values[k] };
    }
    // A dictionary has its members in the order of their names
    return { hash: out.hash, hostname: out.hostname, inputs, password: out.password, pathname: out.pathname, port: out.port, protocol: out.protocol, search: out.search, username: out.username };
  };
  const toInput = (v, where) => typeof v === 'object' || typeof v === 'function' || v === undefined ? toInit(v, where) : `${v}`.toWellFormed();

  class URLPattern {
    constructor(input = undefined, baseURL = undefined, options = undefined) {
      const where = "Failed to construct 'URLPattern': ";
      if (arguments.length < 3 && (typeof baseURL === 'object' || typeof baseURL === 'function') && baseURL !== null) { options = baseURL; baseURL = undefined; }
      input = toInput(input, where);
      if (baseURL !== undefined) baseURL = `${baseURL}`.toWellFormed();
      const ignoreCase = !!(options && options.ignoreCase);
      let init = input;
      if (typeof input === 'string') {
        init = parseString(input);
        if (baseURL === undefined && init.protocol === undefined) wrong(where + "Relative constructor string '" + input + "' must have a base URL passed as the second argument.");
        if (baseURL !== undefined) init.baseURL = baseURL;
      } else if (baseURL !== undefined) wrong(where + 'Invalid second argument baseURL provided with a URLPatternInit input. Use the URLPatternInit.baseURL property instead.');
      const v = processInit(init, false, {}), s = {};
      for (const k of parts) if (v[k] === undefined) v[k] = '*';
      if (isSpecial(v.protocol) && v.port !== '' && special[v.protocol] === v.port) v.port = '';
      s.protocol = compile(v.protocol, canonical.protocol, plain);
      s.username = compile(v.username, canonical.username, plain);
      s.password = compile(v.password, canonical.password, plain);
      s.hostname = compile(v.hostname, isAddress(v.hostname) ? canonical.address : canonical.hostname, host);
      s.port = compile(v.port, (p) => canonical.port(p), plain);
      s.pathname = matchesSpecial(s.protocol) ? compile(v.pathname, canonical.pathname, path, ignoreCase) : compile(v.pathname, canonical.opaque, plain, ignoreCase);
      s.search = compile(v.search, canonical.search, plain, ignoreCase);
      s.hash = compile(v.hash, canonical.hash, plain, ignoreCase);
      states.set(this, s);
    }
    test(input = undefined, baseURL = undefined) {
      const where = "Failed to execute 'test' on 'URLPattern': ";
      return match(this, toInput(input, where), baseURL === undefined ? undefined : `${baseURL}`.toWellFormed(), where) !== null;
    }
    exec(input = undefined, baseURL = undefined) {
      const where = "Failed to execute 'exec' on 'URLPattern': ";
      return match(this, toInput(input, where), baseURL === undefined ? undefined : `${baseURL}`.toWellFormed(), where);
    }
    get hasRegExpGroups() { const s = stateOf(this); return parts.some((k) => s[k].own); }
  }
  for (const k of parts) Object.defineProperty(URLPattern.prototype, k, { get: Object.getOwnPropertyDescriptor({ get [k]() { return stateOf(this)[k].text; } }, k).get, enumerable: true, configurable: true });
  for (const k of ['test', 'exec', 'hasRegExpGroups']) Object.defineProperty(URLPattern.prototype, k, { enumerable: true });
  W.URLPattern = URLPattern;
  });
})(globalThis, this);
)JS"
