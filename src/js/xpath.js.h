// XPath 1.0 and the DOM interface to it (DOM 8)
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
// A chunk of js_engine.cc that is loaded with its first use

R"JS(
(function(G, _H) {
  const { DOMException, Node } = G, htmlNs = 'http://www.w3.org/1999/xhtml';
  const axes = { // the nearest first
    child: (n) => Array.from(n.childNodes || []),
    self: (n) => [n],
    parent: (n) => [parentOf(n)].filter(Boolean),
    ancestor(n) { const out = []; while ((n = parentOf(n))) out.push(n); return out; },
    'ancestor-or-self': (n) => [n, ...axes.ancestor(n)],
    descendant(n) {
      const out = [];
      for (let at = n.firstChild; at;) {
        out.push(at);
        let next = at.firstChild;
        for (; !next && at !== n; at = at.parentNode) next = at.nextSibling;
        at = next;
      }
      return out;
    },
    'descendant-or-self': (n) => [n, ...axes.descendant(n)],
    'following-sibling'(n) { const out = []; while ((n = n.nodeType === 2 ? null : n.nextSibling)) out.push(n); return out; },
    'preceding-sibling'(n) { const out = []; while ((n = n.nodeType === 2 ? null : n.previousSibling)) out.push(n); return out; },
    following(n) {
      const out = n.nodeType === 2 ? axes.descendant(n.ownerElement) : [];
      for (const up of axes['ancestor-or-self'](n)) for (const s of axes['following-sibling'](up)) out.push(...axes['descendant-or-self'](s));
      return out;
    },
    preceding: (n) => axes['ancestor-or-self'](n).flatMap((up) => axes['preceding-sibling'](up).flatMap((s) => axes['descendant-or-self'](s).reverse())),
    attribute: (n) => n.nodeType === 1 ? Array.from(n.attributes).filter((a) => a.namespaceURI !== 'http://www.w3.org/2000/xmlns/') : [],
    namespace: () => []
  };
  const parentOf = (n) => n.nodeType === 2 ? n.ownerElement : n.parentNode;
  const textOf = (n) => n.nodeType === 2 ? n.value : n.nodeType === 9 ? (n.documentElement ? n.documentElement.textContent : '') : n.textContent || '';
  const before = (a, b) => {
    const x = a.nodeType === 2 ? a.ownerElement : a, y = b.nodeType === 2 ? b.ownerElement : b;
    if (x !== y) return x.compareDocumentPosition(y) & 4 ? -1 : 1;
    if (a === x || b === y) return a === x ? -1 : 1;
    const all = Array.from(x.attributes);
    return all.indexOf(a) - all.indexOf(b);
  };
  const ordered = (nodes) => Array.from(new Set(nodes)).sort(before);

  const isSet = Array.isArray;
  const toText = (v) => isSet(v) ? (v.length ? textOf(v[0]) : '') : typeof v === 'number' ? (Object.is(v, -0) ? '0' : decimal(v)) : String(v);
  const toNumber = (v) => {
    if (typeof v === 'number') return v;
    if (typeof v === 'boolean') return +v;
    const t = toText(v).replace(/^[ \t\r\n]+|[ \t\r\n]+$/g, '');
    return /^-?(?:\d+(?:\.\d*)?|\.\d+)$/.test(t) ? +t : NaN;
  };
  const toTruth = (v) => isSet(v) ? v.length > 0 : typeof v === 'number' ? v === v && v !== 0 : !!v;
  const decimal = (v) => { // without an exponent
    const s = String(v), m = /^(-?)(\d)(?:\.(\d+))?e([+-]\d+)$/.exec(s);
    if (!m) return s;
    const digits = m[2] + (m[3] || ''), e = +m[4];
    return m[1] + (e < 0 ? '0.' + '0'.repeat(-e - 1) + digits : digits + '0'.repeat(e + 1 - digits.length));
  };
  const compare = (op, a, b) => {
    const order = op !== '=' && op !== '!=';
    const one = (x, y) => {
      if (order || typeof x === 'number' || typeof y === 'number') { x = toNumber(x); y = toNumber(y); }
      return op === '=' ? x === y : op === '!=' ? x !== y : op === '<' ? x < y : op === '>' ? x > y : op === '<=' ? x <= y : x >= y;
    };
    if (isSet(a) && isSet(b)) { const ys = b.map(textOf); return a.some((n) => { const x = textOf(n); return ys.some((y) => one(x, y)); }); }
    if (!isSet(a) && !isSet(b)) return !order && (typeof a === 'boolean' || typeof b === 'boolean') ? one(toTruth(a), toTruth(b)) : one(a, b);
    const set = isSet(a) ? a : b, other = isSet(a) ? b : a;
    if (typeof other === 'boolean') return isSet(a) ? one(toTruth(a), b) : one(a, toTruth(b));
    return set.some((n) => isSet(a) ? one(textOf(n), other) : one(other, textOf(n)));
  };
  const nameOf = (v, c, get) => { const n = v === undefined ? c.node : v[0]; return n && (n.nodeType === 1 || n.nodeType === 2 || n.nodeType === 7) ? get(n) || '' : ''; };
  // name: [least and most arguments, whether the first is a set of nodes, function]
  const functions = {
    last: [0, 0, 0, (c) => c.size], position: [0, 0, 0, (c) => c.at], count: [1, 1, 1, (c, v) => v.length],
    id: [1, 1, 0, (c, v) => {
      const doc = c.node.nodeType === 9 ? c.node : c.node.ownerDocument;
      return ordered((isSet(v) ? v.map(textOf) : [toText(v)]).join(' ').split(/[ \t\r\n]+/).map((id) => id && doc.getElementById(id)).filter(Boolean));
    }],
    'local-name': [0, 1, 1, (c, v) => nameOf(v, c, (n) => n.localName || n.nodeName)], 'namespace-uri': [0, 1, 1, (c, v) => nameOf(v, c, (n) => n.namespaceURI)],
    name: [0, 1, 1, (c, v) => nameOf(v, c, (n) => n.prefix ? n.prefix + ':' + n.localName : n.localName || n.nodeName)],
    string: [0, 1, 0, (c, v = [c.node]) => toText(v)], concat: [2, Infinity, 0, (c, ...v) => v.map(toText).join('')],
    'starts-with': [2, 2, 0, (c, a, b) => toText(a).startsWith(toText(b))], contains: [2, 2, 0, (c, a, b) => toText(a).includes(toText(b))],
    'substring-before': [2, 2, 0, (c, a, b) => { a = toText(a); return a.slice(0, Math.max(0, a.indexOf(toText(b)))); }],
    'substring-after': [2, 2, 0, (c, a, b) => { a = toText(a); b = toText(b); const i = a.indexOf(b); return i < 0 ? '' : a.slice(i + b.length); }],
    substring: [2, 3, 0, (c, text, from, n) => {
      const start = round(toNumber(from)), end = n === undefined ? Infinity : start + round(toNumber(n));
      return Array.from(toText(text)).filter((_, i) => i + 1 >= start && i + 1 < end).join('');
    }],
    'string-length': [0, 1, 0, (c, v = [c.node]) => Array.from(toText(v)).length],
    'normalize-space': [0, 1, 0, (c, v = [c.node]) => toText(v).replace(/[ \t\r\n]+/g, ' ').replace(/^ | $/g, '')],
    translate: [3, 3, 0, (c, text, from, to) => {
      const map = new Map();
      to = Array.from(toText(to));
      Array.from(toText(from)).forEach((ch, i) => { if (!map.has(ch)) map.set(ch, to[i] ?? ''); });
      return Array.from(toText(text), (ch) => map.get(ch) ?? ch).join('');
    }],
    boolean: [1, 1, 0, (c, v) => toTruth(v)], not: [1, 1, 0, (c, v) => !toTruth(v)], true: [0, 0, 0, () => true], false: [0, 0, 0, () => false],
    lang: [1, 1, 0, (c, v) => {
      const want = toText(v).toLowerCase();
      for (let n = c.node; n; n = parentOf(n)) {
        const has = n.nodeType === 1 ? n.getAttributeNS('http://www.w3.org/XML/1998/namespace', 'lang') : null;
        if (has !== null) return has.toLowerCase() === want || has.toLowerCase().startsWith(want + '-');
      }
      return false;
    }],
    number: [0, 1, 0, (c, v = [c.node]) => toNumber(v)], sum: [1, 1, 1, (c, v) => v.reduce((all, n) => all + toNumber(textOf(n)), 0)],
    floor: [1, 1, 0, (c, v) => Math.floor(toNumber(v))], ceiling: [1, 1, 0, (c, v) => Math.ceil(toNumber(v))], round: [1, 1, 0, (c, v) => round(toNumber(v))]
  };
  const round = (v) => Math.floor(v + 0.5);

  // Gives a function of { node, at, size } for the text
  const compile = (text, resolver) => {
    const fail = () => { throw new DOMException(`The string '${text}' is not a valid XPath expression.`, 'SyntaxError'); };
    const ncname = '[\\p{L}_][\\p{L}\\p{N}\\p{M}_.\\u00b7-]*';
    const next = new RegExp(`[ \\t\\r\\n]*(?:(\\d+(?:\\.\\d*)?|\\.\\d+)|("[^"]*"|'[^']*')|(${ncname}(?::(?!:)(?:${ncname}|\\*))?)|(\\/\\/|::|\\.\\.|!=|<=|>=|[-/.|+=<>()\\[\\]@,*$]))`, 'uy');
    const tokens = [];
    const end = text.replace(/[ \t\r\n]+$/, '').length;
    for (let at = 0; at < end; at = next.lastIndex) {
      next.lastIndex = at;
      const m = next.exec(text), last = tokens[tokens.length - 1];
      if (!m) fail();
      const operand = last && !(last.kind === 'op' && !/^(?:\)|\]|\.|\.\.|\*name)$/.test(last.text)); // what ends before this is complete: an operator follows
      if (m[1] !== undefined) tokens.push({ kind: 'number', text: m[1] });
      else if (m[2] !== undefined) tokens.push({ kind: 'text', text: m[2].slice(1, -1) });
      else if (m[3] !== undefined) tokens.push(operand && /^(?:and|or|div|mod)$/.test(m[3]) ? { kind: 'op', text: m[3] } : { kind: 'name', text: m[3] });
      else tokens.push(m[4] === '*' && !operand ? { kind: 'name', text: '*' } : { kind: 'op', text: m[4] });
    }
    let i = 0;
    const is = (op) => tokens[i]?.kind === 'op' && tokens[i].text === op;
    const accept = (op) => is(op) && !!++i;
    const expect = (op) => { if (!accept(op)) fail(); };
    const namespace = (prefix) => {
      let uri = prefix === 'xml' ? 'http://www.w3.org/XML/1998/namespace' : null;
      if (uri === null && resolver) uri = typeof resolver === 'function' ? resolver(prefix) : resolver.lookupNamespaceURI(prefix);
      if (!uri) throw new DOMException(`The string '${text}' contains unresolvable namespaces.`, 'NamespaceError');
      return String(uri);
    };
    const binary = (ops, below, apply) => () => {
      let left = below();
      for (let op; (op = ops.find(is)); ) { ++i; const a = left, b = below(); left = (c) => apply(op, a, b, c); }
      return left;
    };
    const number = (op, a, b, c) => { const x = toNumber(a(c)), y = toNumber(b(c)); return op === '+' ? x + y : op === '-' ? x - y : op === '*' ? x * y : op === 'div' ? x / y : x % y; };
    const nodes = (v) => { if (!isSet(v)) throw new DOMException('Type conversion failed while evaluating the expression.', 'SyntaxError'); return v; };
    const order = (op, a, b, c) => compare(op, a(c), b(c));
    const or = binary(['or'], binary(['and'], binary(['=', '!='], binary(['<', '>', '<=', '>='], binary(['+', '-'], binary(['*', 'div', 'mod'], () => unary(), number), number), order), order),
      (op, a, b, c) => toTruth(a(c)) && toTruth(b(c))), (op, a, b, c) => toTruth(a(c)) || toTruth(b(c)));
    const unary = () => { if (!accept('-')) return union(); const a = unary(); return (c) => -toNumber(a(c)); };
    const union = binary(['|'], () => path(), (op, a, b, c) => ordered([...nodes(a(c)), ...nodes(b(c))]));
    const kept = (list, test) => list.filter((node, k) => { const v = test({ node, at: k + 1, size: list.length }); return typeof v === 'number' ? v === k + 1 : toTruth(v); });
    const predicates = () => { const all = []; while (accept('[')) { all.push(or()); expect(']'); } return all; };
    const everywhere = (list) => list.flatMap(axes['descendant-or-self']);
    const step = () => {
      if (accept('.')) return (n) => [n];
      if (accept('..')) return axes.parent;
      let axis = 'child', test;
      if (accept('@')) axis = 'attribute';
      else if (tokens[i]?.kind === 'name' && tokens[i + 1]?.kind === 'op' && tokens[i + 1].text === '::') { axis = tokens[i].text; i += 2; if (!Object.hasOwn(axes, axis)) fail(); }
      const name = tokens[i]?.kind === 'name' ? tokens[i++].text : fail(), kind = axis === 'attribute' ? 2 : 1;
      if (is('(')) {
        ++i;
        const types = { node: 0, text: 3, comment: 8, 'processing-instruction': 7 }, type = Object.hasOwn(types, name) ? types[name] : fail();
        const target = type === 7 && tokens[i]?.kind === 'text' ? tokens[i++].text : null;
        expect(')');
        test = (n) => !type || (n.nodeType === type || (type === 3 && n.nodeType === 4)) && (target === null || n.nodeName === target);
      } else if (name === '*') {
        test = (n) => n.nodeType === kind;
      } else {
        const colon = name.indexOf(':'), uri = colon < 0 ? null : namespace(name.slice(0, colon)), local = name.slice(colon + 1), lower = local.replace(/[A-Z]+/g, (s) => s.toLowerCase());
        test = (n) => {
          if (n.nodeType !== kind) return false;
          if (uri !== null) return n.namespaceURI === uri && (local === '*' || n.localName === local);
          // HTML 4.14: a name without a prefix is one of HTML in its documents
          const html = (kind === 2 ? n.ownerElement : n).namespaceURI === htmlNs && n.ownerDocument instanceof G.HTMLDocument;
          return n.localName === (html ? lower : local) && (n.namespaceURI === null || (html && kind === 1));
        };
      }
      const tests = predicates();
      return (n) => tests.reduce(kept, axes[axis](n).filter(test));
    };
    // `start` gives the nodes before the first step
    const steps = (start) => {
      let all = start;
      do {
        const from = all, one = step();
        all = (c) => { const list = nodes(from(c)); return list.length === 1 && one !== axes.parent ? ordered(one(list[0])) : ordered(list.flatMap(one)); };
        if (is('//')) { const deep = all; all = (c) => everywhere(deep(c)); }
      } while (accept('/') || accept('//'));
      return all;
    };
    const startsStep = () => tokens[i]?.kind === 'name' || ['.', '..', '@'].some(is);
    const path = () => {
      const t = tokens[i], root = (c) => { let n = c.node; for (let up; (up = parentOf(n)); ) n = up; return [n]; };
      if (!t) fail();
      if (accept('/')) return startsStep() ? steps(root) : root;
      if (accept('//')) return steps((c) => everywhere(root(c)));
      const call = t.kind === 'name' && tokens[i + 1]?.text === '(' && tokens[i + 1].kind === 'op' && !/^(?:node|text|comment|processing-instruction)$/.test(t.text);
      if (!call && startsStep()) return steps((c) => [c.node]);
      let value;
      ++i;
      if (t.kind === 'number') { const v = +t.text; value = () => v; }
      else if (t.kind === 'text') value = () => t.text;
      else if (t.kind === 'op' && t.text === '(') { value = or(); expect(')'); }
      else if (call) {
        const args = [], f = Object.hasOwn(functions, t.text) ? functions[t.text] : fail();
        ++i;
        if (!is(')')) do args.push(or()); while (accept(','));
        expect(')');
        if (args.length < f[0] || args.length > f[1]) fail();
        value = (c) => { const v = args.map((a) => a(c)); if (f[2] && v.length) nodes(v[0]); return f[3](c, ...v); };
      } else fail();
      const tests = predicates();
      if (tests.length) { const from = value; value = (c) => tests.reduce(kept, nodes(from(c))); }
      if (accept('/')) return steps(value);
      if (accept('//')) { const from = value; return steps((c) => everywhere(nodes(from(c)))); }
      return value;
    };
    const all = or();
    if (i < tokens.length) fail();
    return all;
  };

  let making = false;
  const guard = () => { if (!making) throw new TypeError('Illegal constructor'); making = false; };
  class XPathResult {
    constructor(value, type) {
      guard();
      const own = isSet(value) ? 4 : typeof value === 'number' ? 1 : typeof value === 'string' ? 2 : 3;
      type = type || own;
      if (type > 3 && own !== 4) throw new TypeError('The result is not a node set, and therefore cannot be converted to the desired type.');
      this._type = type;
      this._next = 0;
      this._changes = _H.__brwsr_tree_changes();
      this._value = type === 1 ? toNumber(value) : type === 2 ? toText(value) : type === 3 ? toTruth(value) : value;
    }
    _as(...types) { if (!types.includes(this._type)) throw new TypeError('The result type is not one that has this member.'); return this._value; }
    get resultType() { return this._type; }
    get numberValue() { return this._as(1); }
    get stringValue() { return this._as(2); }
    get booleanValue() { return this._as(3); }
    get singleNodeValue() { return this._as(8, 9)[0] || null; }
    get invalidIteratorState() { return (this._type === 4 || this._type === 5) && this._changes !== _H.__brwsr_tree_changes(); }
    get snapshotLength() { return this._as(6, 7).length; }
    iterateNext() {
      const nodes = this._as(4, 5);
      if (this.invalidIteratorState) throw new DOMException("Failed to execute 'iterateNext' on 'XPathResult': The document has mutated since the result was returned.", 'InvalidStateError');
      return nodes[this._next++] || null;
    }
    snapshotItem(index) { return this._as(6, 7)[index >>> 0] || null; }
  }
  for (const to of [XPathResult, XPathResult.prototype]) ['ANY', 'NUMBER', 'STRING', 'BOOLEAN', 'UNORDERED_NODE_ITERATOR', 'ORDERED_NODE_ITERATOR', 'UNORDERED_NODE_SNAPSHOT', 'ORDERED_NODE_SNAPSHOT', 'ANY_UNORDERED_NODE', 'FIRST_ORDERED_NODE']
    .forEach((k, value) => Object.defineProperty(to, k + '_TYPE', { value, enumerable: true }));
  class XPathExpression {
    constructor(run) { guard(); this._run = run; }
    evaluate(node, type = 0) {
      if (!(node instanceof Node)) throw new TypeError("Failed to execute 'evaluate' on 'XPathExpression': parameter 1 is not of type 'Node'.");
      type &= 0xffff;
      if (type > 9) type = 0;
      const value = this._run({ node, at: 1, size: 1 });
      making = true;
      return new XPathResult(value, type);
    }
  }
  const members = {
    createExpression(expression, resolver = null) {
      if (!arguments.length) throw new TypeError("Failed to execute 'createExpression': 1 argument required, but only 0 present.");
      const run = compile(String(expression), resolver);
      making = true;
      return new XPathExpression(run);
    },
    createNSResolver(node) {
      if (!(node instanceof Node)) throw new TypeError("Failed to execute 'createNSResolver': parameter 1 is not of type 'Node'.");
      return node;
    },
    evaluate(expression, node, resolver = null, type = 0) {
      if (arguments.length < 2) throw new TypeError(`Failed to execute 'evaluate': 2 arguments required, but only ${arguments.length} present.`);
      return members.createExpression(expression, resolver).evaluate(node, type);
    }
  };
  class XPathEvaluator {}
  for (const k in members) Object.defineProperty(XPathEvaluator.prototype, k, { value: members[k], writable: true, enumerable: true, configurable: true });
  _H.__brwsr_xpath = members;
  Object.assign(G, { XPathResult, XPathExpression, XPathEvaluator });
})(globalThis, this);
)JS"
