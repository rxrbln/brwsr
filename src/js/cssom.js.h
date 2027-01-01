// CSS Object Model of the prelude: style sheets and their rules
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
// Part of kWebApiPrelude in js_engine.cc

R"JS(
  // --- CSS Object Model (CSSOM 6, css-conditional, css-cascade, css-nesting) ---
  const _css = new WeakMap(); // state of sheets, rules and lists of media queries
  const _cssItems = _H.__brwsr_css_items; // text, whether it is a whole sheet -> head, block or null, head, ...
  const _cssPrelude = _H.__brwsr_css_prelude;
  const _needRule = (args) => { if (!args.length) throw new TypeError("Failed to execute 'insertRule': 1 argument required, but only 0 present."); };
  const _index = /^(?:0|[1-9]\d*)$/;
  // An object whose indexes are those of a list
  const _indexed = (o, list) => {
    const p = new Proxy(o, {
      get(t, key) { return typeof key === 'string' && _index.test(key) ? list(p)[key] : Reflect.get(t, key, p); },
      set(t, key, value) { return Reflect.set(t, key, value, p); }, // the setters need the state of p
      has(t, key) { return typeof key === 'string' && _index.test(key) ? list(p)[key] !== undefined : key in t; }
    });
    return p;
  };
  const _noConstructor = () => { throw new TypeError('Illegal constructor'); };
  const _splice = Array.prototype.splice;

  class MediaList {
    constructor() { _noConstructor(); }
    get mediaText() { return _cssPrelude('m', _css.get(this).get()); }
    set mediaText(v) { _css.get(this).set(v === null ? '' : String(v)); }
    get length() { return _mediaQueries(this).length; }
    item(i) { const q = _mediaQueries(this)[i >>> 0]; return q === undefined ? null : q; }
    appendMedium(medium) {
      const list = _mediaQueries(this), q = _cssPrelude('m', medium);
      if (q && !list.includes(q)) this.mediaText = [...list, q].join(', ');
    }
    deleteMedium(medium) {
      const list = _mediaQueries(this), gone = _cssPrelude('m', medium), rest = list.filter((q) => q !== gone);
      if (rest.length === list.length) throw new G.DOMException("Failed to execute 'deleteMedium' on 'MediaList': Failed to delete '" + medium + "'.", 'NotFoundError');
      this.mediaText = rest.join(', ');
    }
    toString() { return this.mediaText; }
  }
  const _mediaQueries = (list) => list.mediaText.split(',').map((q) => q.trim()).filter(Boolean);
  function _mediaList(get, set) {
    const list = _indexed(Object.create(MediaList.prototype), _mediaQueries);
    _css.set(list, { get, set });
    return list;
  }

  class CSSRuleList {
    constructor() { _noConstructor(); }
    item(i) { const rule = this[i >>> 0]; return rule === undefined ? null : rule; }
  }
  Object.defineProperty(CSSRuleList.prototype, Symbol.iterator, { value: Array.prototype[Symbol.iterator], writable: true, configurable: true });

  class CSSRule {
    constructor() { _noConstructor(); }
    get cssText() { return _ruleText(_css.get(this)); }
    set cssText(_) {}
    get parentRule() { return _css.get(this).parent; }
    get parentStyleSheet() { return _css.get(this).sheet; }
    get type() { return 0; }
  }
  ['STYLE', 'CHARSET', 'IMPORT', 'MEDIA', 'FONT_FACE', 'PAGE', 'KEYFRAMES', 'KEYFRAME', 'MARGIN', 'NAMESPACE', 'COUNTER_STYLE', 'SUPPORTS', '', 'FONT_FEATURE_VALUES'].forEach((name, i) => {
    if (name) for (const o of [CSSRule, CSSRule.prototype]) Object.defineProperty(o, name + '_RULE', { value: i + 1, enumerable: true });
  });
  class CSSGroupingRule extends CSSRule {
    get cssRules() { return _subRules(_css.get(this)); }
    insertRule(rule, index = 0) { _needRule(arguments); return _insertRule(_css.get(this), rule, index, this.constructor.name); }
    deleteRule(index) { if (!arguments.length) throw new TypeError("Failed to execute 'deleteRule': 1 argument required, but only 0 present."); _deleteRule(_css.get(this), index, this.constructor.name); }
  }
  class CSSStyleRule extends CSSRule {
    get type() { return 1; }
    get selectorText() { return _shown(_css.get(this)); }
    set selectorText(v) {
      const d = _css.get(this), text = String(v).trim();
      if (d.parent ? text : _H.__brwsr_valid_selector(text)) { d.head = text; _ruleChanged(d); }
    }
    get style() { return _ruleStyle(_css.get(this)); }
    set style(v) { this.style.cssText = v; }
    get cssRules() { return _subRules(_css.get(this)); }
    insertRule(rule, index = 0) { _needRule(arguments); return _insertRule(_css.get(this), rule, index, 'CSSStyleRule'); }
    deleteRule(index) { if (!arguments.length) throw new TypeError("Failed to execute 'deleteRule': 1 argument required, but only 0 present."); _deleteRule(_css.get(this), index, 'CSSStyleRule'); }
  }
  class CSSNestedDeclarations extends CSSRule {
    get style() { return _ruleStyle(_css.get(this)); }
    set style(v) { this.style.cssText = v; }
  }
  class CSSConditionRule extends CSSGroupingRule {
    get conditionText() { return _prelude(this); }
  }
  class CSSMediaRule extends CSSConditionRule {
    get type() { return 4; }
    get media() {
      const d = _css.get(this);
      return d.media || (d.media = _mediaList(() => _prelude(this), (v) => { d.head = '@media ' + v; _ruleChanged(d); }));
    }
    set media(v) { this.media.mediaText = v; }
  }
  class CSSSupportsRule extends CSSConditionRule { get type() { return 12; } }
  class CSSContainerRule extends CSSConditionRule {
    get containerName() { const m = /^(?!not\b)[-\w]+(?!\()(?=\s|$)/i.exec(_prelude(this)); return m ? m[0] : ''; }
    get containerQuery() { return _prelude(this).slice(this.containerName.length).trim(); }
  }
  class CSSLayerBlockRule extends CSSGroupingRule { get name() { return _prelude(this); } }
  class CSSLayerStatementRule extends CSSRule { get nameList() { return Object.freeze(_prelude(this).split(',').map((s) => s.trim())); } }
  class CSSScopeRule extends CSSGroupingRule {
    get start() { const m = /^\((.*?)\)\s*(?:to\s*\(|$)/s.exec(_prelude(this)); return m ? m[1].trim() : null; }
    get end() { const m = /(?:^|\)\s*)to\s*\((.*)\)$/s.exec(_prelude(this)); return m ? m[1].trim() : null; }
  }
  class CSSStartingStyleRule extends CSSGroupingRule {}
  class CSSImportRule extends CSSRule {
    get type() { return 3; }
    get href() { const m = _importParts(this); return m[1] || m[2] || m[3] || ''; }
    get layerName() { const m = /^layer(?:\(([^)]*)\))?(?=\s|$)/i.exec(_importParts(this)[4]); return m ? (m[1] || '').trim() : null; }
    get supportsText() { const m = /(?:^|\s)supports\((.*?)\)(?=\s|$)/is.exec(_importParts(this)[4]); return m ? m[1].trim() : null; }
    get media() {
      const rest = () => _importParts(this)[4].replace(/^layer(\([^)]*\))?(?=\s|$)/i, '').trim().replace(/^supports\(.*?\)(?=\s|$)/is, '').trim();
      const d = _css.get(this);
      return d.media || (d.media = _mediaList(rest, (v) => { const old = rest(), all = _shown(d); d.head = (old ? all.slice(0, -old.length) : all + ' ') + v; _ruleChanged(d); }));
    }
    get styleSheet() { return null; } // the imported sheet is not visible to scripts
  }
  class CSSNamespaceRule extends CSSRule {
    get type() { return 10; }
    get prefix() { const m = /^([-\w]+)\s+(?!\()/.exec(_prelude(this)); return m ? m[1] : ''; }
    get namespaceURI() { const m = /(?:url\()?["']?([^"')]*)["']?\)?$/.exec(_prelude(this).slice(this.prefix.length).trim()); return m ? m[1] : ''; }
  }
  class CSSFontFaceRule extends CSSRule {
    get type() { return 5; }
    get style() { const d = _css.get(this); return d.style || (d.style = _descriptors(d)); }
  }
  class CSSPageRule extends CSSGroupingRule {
    get type() { return 6; }
    get selectorText() { return _prelude(this); }
    set selectorText(v) { const d = _css.get(this); d.head = ('@page ' + v).trim(); _ruleChanged(d); }
    get style() { return _ruleStyle(_css.get(this)); }
  }
  class CSSCounterStyleRule extends CSSRule { get type() { return 11; } get name() { return _prelude(this); } }
  class CSSPropertyRule extends CSSRule {
    get name() { return _prelude(this); }
    get syntax() { return (_descriptor(this, 'syntax') || '').replace(/^["']|["']$/g, ''); }
    get inherits() { return _descriptor(this, 'inherits') === 'true'; }
    get initialValue() { return _descriptor(this, 'initial-value'); }
  }
  class CSSKeyframesRule extends CSSRule {
    get type() { return 7; }
    get name() { return _prelude(this).replace(/^(["'])(.*)\1$/, '$2'); }
    set name(v) { const d = _css.get(this); d.head = d.head.split(/\s/, 1)[0] + ' ' + v; _ruleChanged(d); }
    get cssRules() { return _subRules(_css.get(this)); }
    get length() { return this.cssRules.length; }
    appendRule(rule) {
      const d = _css.get(this), items = _cssItems(String(rule));
      if (items.length === 2 && items[1] !== null) _placeRule(d, _newRule(CSSKeyframeRule, items[0], items[1], this, d.sheet), this.cssRules.length);
    }
    findRule(key) {
      const list = this.cssRules, wanted = _keyText(key);
      for (let i = list.length; i-- > 0;) if (_keyText(list[i].keyText) === wanted) return list[i];
      return null;
    }
    deleteRule(key) {
      const rule = this.findRule(key);
      if (rule) _deleteRule(_css.get(this), Array.prototype.indexOf.call(this.cssRules, rule), 'CSSKeyframesRule');
    }
  }
  class CSSKeyframeRule extends CSSRule {
    get type() { return 8; }
    get keyText() { return _keyText(_css.get(this).head); }
    set keyText(v) { const d = _css.get(this); d.head = String(v); _ruleChanged(d); }
    get style() { return _ruleStyle(_css.get(this)); }
    set style(v) { this.style.cssText = v; }
  }
  const _keyText = (key) => String(key).toLowerCase().split(',').map((k) => ({ from: '0%', to: '100%' })[k = k.trim()] || k).join(', ');
  const _quoted = (_, a, b, c) => 'url("' + (a || b || c || '').replace(/"/g, '\\"') + '")';
  const _shownPreludes = {
    media: (t) => _cssPrelude('m', t), container: (t) => _cssPrelude('c', t),
    layer: (t) => _cssPrelude('p', t).split(/\s*,\s*/).join(', '),
    scope: (t) => t.replace(/^(to\s*)?\(([\s\S]*?)\)(?=\s*(?:to\s*\(|$))|(?:\s*\bto\s*)\(([\s\S]*)\)$/gi, (_, to, a, b) => b === undefined ? (to ? 'to ' : '') + '(' + _cssPrelude('s', a) + ')' : ' to (' + _cssPrelude('s', b) + ')'),
    import: (t) => _cssPrelude('p', t.replace(/^(["'])(.*?)\1/, 'url($1$2$1)').replace(/^url\(\s*(?:"([^"]*)"|'([^']*)'|([^)\s]*))\s*\)/i, _quoted)),
    namespace: (t) => _cssPrelude('p', t).replace(/(["'])([^"']*)\1$/, 'url("$2")').replace(/url\(\s*(?:"([^"]*)"|'([^']*)'|([^)\s]*))\s*\)+$/i, _quoted)
  };
  // The head of a rule in the form of CSSOM 6.4; `head` stays what the engine reads
  function _shown(d) {
    if (d.shown !== undefined) return d.shown;
    if (d.head[0] !== '@') return d.shown = d.type === CSSStyleRule ? _cssPrelude(d.parent && _inside(_css.get(d.parent), CSSStyleRule) ? 'n' : 's', d.head) : d.head;
    const at = /^@[-\w]+/.exec(d.head)[0], name = at.toLowerCase(), rest = d.head.slice(at.length).trim(), own = _shownPreludes[name.slice(1)];
    const text = own ? own(rest) : _cssPrelude('p', rest);
    return d.shown = name + (text && ' ' + text);
  }
  const _prelude = (rule) => _shown(_css.get(rule)).replace(/^@[-\w]+\s*/, '');
  const _importParts = (rule) => /^(?:url\(\s*(?:"([^"]*)"|'([^']*)'|([^)\s]*))\s*\)|(?=["']))\s*([\s\S]*)$/i.exec(_prelude(rule).replace(/^(["'])(.*?)\1/, 'url($1$2$1)')) || ['', '', '', '', ''];

  const _atRules = {
    media: CSSMediaRule, supports: CSSSupportsRule, container: CSSContainerRule, layer: CSSLayerBlockRule, scope: CSSScopeRule, 'starting-style': CSSStartingStyleRule,
    'font-face': CSSFontFaceRule, page: CSSPageRule, 'counter-style': CSSCounterStyleRule, property: CSSPropertyRule, keyframes: CSSKeyframesRule, '-webkit-keyframes': CSSKeyframesRule
  };
  const _atStatements = { import: CSSImportRule, namespace: CSSNamespaceRule, layer: CSSLayerStatementRule };

  const _ident = '(?:--|-?(?:[a-z_\\u0080-\\uffff]|\\\\.))(?:[-\\w\\u0080-\\uffff]|\\\\.)*', _layer = _ident + '(?:\\.' + _ident + ')*';
  const _layers = new RegExp('^' + _layer + '(?:\\s*,\\s*' + _layer + ')*$', 'i'), _oneLayer = new RegExp('^(?:' + _layer + ')?$', 'i'), _name = new RegExp('^(?:' + _ident + '|(["\']).*\\1)$', 'is');
  function _validPrelude(name, text, block) {
    switch (name) {
    case 'layer': return (block === null ? _layers : _oneLayer).test(text);
    case 'keyframes': case '-webkit-keyframes': case 'counter-style': return _name.test(text);
    case 'container': case 'supports': case 'import': case 'namespace': return text !== '';
    case 'property': return text.startsWith('--') && /(?:^|[;\s])syntax\s*:/i.test(block) && /(?:^|[;\s])inherits\s*:/i.test(block);
    default: return true;
    }
  }

  // block: text of the rule as it is; text: of the whole rule, null when it has to be made again
  function _newRule(type, head, block, parent, sheet) {
    let rule = Object.create(type.prototype);
    if (type === CSSKeyframesRule) rule = _indexed(rule, (keyframes) => keyframes.cssRules);
    _css.set(rule, { rule, type, head, block, parent, sheet, list: null, style: null, media: null, text: type === CSSNestedDeclarations ? block : block === null ? head + ';' : head + '{' + block + '}' });
    return rule;
  }
  const _inside = (d, ...types) => { for (let x = d; x; x = _css.get(x.parent)) if (types.includes(x.type)) return true; return false; };
  function _parseRule(head, block, parent, sheet) {
    if (head[0] === '@') {
      const name = /^@[-\w]*/.exec(head)[0].slice(1).toLowerCase(), types = block === null ? _atStatements : _atRules;
      return Object.hasOwn(types, name) && _validPrelude(name, head.slice(name.length + 1).trim(), block) ? _newRule(types[name], head, block, parent, sheet) : null;
    }
    return block !== null && head && _H.__brwsr_valid_selector(head, !!parent && _inside(_css.get(parent), CSSStyleRule, CSSScopeRule)) ? _newRule(CSSStyleRule, head, block, parent, sheet) : null;
  }
  function _parseRules(text, parent, sheet) {
    const list = Object.setPrototypeOf([], CSSRuleList.prototype), items = text ? _cssItems(text, !parent) : [], d = parent && _css.get(parent);
    const nested = d && _inside(d, CSSStyleRule);
    let own = d && d.type === CSSStyleRule, decls = '', n = 0;
    const flush = () => {
      if (own) d.decls = decls; // those before the first rule belong to the rule itself
      else if (decls) list[n++] = _newRule(CSSNestedDeclarations, '', decls, parent, sheet);
      own = false;
      decls = '';
    };
    let late = d ? 2 : 0; // 1: no @import any more, 2: no @namespace either
    for (let i = 0; i < items.length; i += 2) {
      const head = items[i], block = items[i + 1];
      if (d && d.type === CSSKeyframesRule) {
        if (block !== null) list[n++] = _newRule(CSSKeyframeRule, head, block, parent, sheet);
      } else if (nested && head[0] !== '@' && (block === null || head.startsWith('--'))) {
        decls += head + (block === null ? '' : '{' + block + '}') + ';';
      } else {
        if (own || decls) flush();
        const rule = _parseRule(head, block, parent, sheet);
        const type = rule && _css.get(rule).type;
        if (!rule || (late && type === CSSImportRule) || (late > 1 && type === CSSNamespaceRule)) continue;
        if (type !== CSSImportRule && !(type === CSSLayerStatementRule && !late)) late = type === CSSNamespaceRule ? 1 : 2;
        list[n++] = rule;
      }
    }
    if (own || decls) flush();
    return list;
  }
  function _subRules(d) { return d.list || (d.list = _parseRules(d.block, d.rule, d.sheet)); }
  // Declarations of the rule itself, without nested rules
  function _ruleDecls(d) {
    if (d.decls === undefined) {
      if (d.type === CSSStyleRule && d.block.includes('{')) _subRules(d);
      else d.decls = d.block;
    }
    return d.decls;
  }
  // What the style engine reads
  function _ruleSource(d) {
    if (d.text !== null) return d.text;
    const inner = (d.style || d.type === CSSStyleRule ? _ruleDecls(d).replace(/;?\s*$/, ';') : d.list ? '' : d.block) +
      (d.list ? Array.prototype.map.call(d.list, (rule) => _ruleSource(_css.get(rule))).join('\n') : '');
    return d.text = d.type === CSSNestedDeclarations ? inner : d.block === null ? d.head + ';' : d.head + '{' + inner + '}';
  }
  const _descriptorText = (v) => v.replace(/"[^"]*"|'[^']*'|url\(\s*([^"')\s]+)\s*\)|local\(\s*([^"')]+?)\s*\)|\s*,\s*|\s+/gi, (m, url, local) => url ? 'url("' + url + '")' : local ? 'local("' + local + '")' : m.includes(',') && !/["']/.test(m) ? ', ' : /^\s/.test(m) ? ' ' : m);
  const _declList = (text) => _declarations(text).map(([k, v]) => k + ': ' + _descriptorText(v) + ';').join(' ');
  function _ruleText(d) {
    const head = d.type === CSSKeyframeRule ? _keyText(d.head) : _shown(d);
    if (d.block === null) return head + ';';
    if (d.type === CSSFontFaceRule || d.type === CSSPropertyRule || d.type === CSSCounterStyleRule) {
      const all = _declList(d.decls === undefined ? d.block : d.decls);
      return head + ' { ' + all + (all && ' ') + '}';
    }
    const styled = 'style' in d.type.prototype, decls = styled ? _H.__brwsr_css_text(_ruleDecls(d)) : '';
    if (d.type === CSSNestedDeclarations) return decls;
    const rules = d.type === CSSKeyframeRule ? [] : _subRules(d);
    if (styled && !rules.length) return head + ' { ' + decls + (decls && ' ') + '}';
    const inner = (decls && '\n  ' + decls) + Array.prototype.map.call(rules, (rule) => '\n  ' + rule.cssText).join('');
    return head + (d.type === CSSKeyframesRule ? ' { ' : ' {') + inner + '\n}';
  }
  function _ruleChanged(d) {
    let top = d;
    for (d.text = null, d.shown = undefined; top.parent; top.text = null) top = _css.get(top.parent);
    const s = top.sheet && _css.get(top.sheet), i = s ? Array.prototype.indexOf.call(s.list, top.rule) : -1;
    if (i >= 0) _sheetChanged(s, i, 1, [_ruleSource(top)]);
  }
  function _ruleStyle(d) {
    if (d.style) return d.style;
    d.element = _rawCreateElement.call(_mainDoc, 'span'); // an attribute holds the declarations
    const base = d.element.style;
    base.cssText = _ruleDecls(d);
    const changed = () => { d.decls = base.cssText; _ruleChanged(d); };
    const own = {
      setProperty(...args) { base.setProperty(...args); changed(); },
      removeProperty(name) { const old = base.removeProperty(name); changed(); return old; },
      getPropertyValue: (name) => base.getPropertyValue(name),
      getPropertyPriority: (name) => base.getPropertyPriority(name),
      item: (i) => base.item(i)
    };
    return d.style = new Proxy(base, {
      get(_t, name) { return name === 'parentRule' ? d.rule : typeof name === 'string' && Object.hasOwn(own, name) ? own[name] : base[name]; },
      set(_t, name, value) { base[name] = value; changed(); return true; }
    });
  }
  // Descriptors of @font-face and @property, which are no properties
  function _declarations(text) {
    const out = [], items = _cssItems(text);
    for (let i = 0; i < items.length; i += 2) {
      const decl = items[i] + (items[i + 1] === null ? '' : '{' + items[i + 1] + '}'), colon = decl.indexOf(':');
      if (colon > 0) out.push([decl.slice(0, colon).trim().toLowerCase(), decl.slice(colon + 1).trim()]);
    }
    return out;
  }
  function _descriptor(rule, name) {
    const found = _declarations(_css.get(rule).block).filter(([k]) => k === name).pop();
    return found ? found[1] : null;
  }
  function _descriptors(d) {
    const map = new Map(_declarations(d.block)), style = Object.create(CSSStyleDeclaration.prototype);
    const text = () => [...map].map(([k, v]) => k + ': ' + v + ';').join(' ');
    const changed = () => { d.decls = text(); _ruleChanged(d); };
    const value = (v) => ({ value: v, writable: true, configurable: true });
    const access = (name) => ({ get: () => map.get(name) || '', set(v) { this.setProperty(name, v); }, enumerable: true, configurable: true });
    for (const name of ['font-family', 'src', 'font-style', 'font-weight', 'font-stretch', 'font-display', 'unicode-range', 'font-variant', 'font-feature-settings', 'ascent-override', 'descent-override', 'line-gap-override', 'size-adjust']) {
      Object.defineProperty(style, name, access(name));
      Object.defineProperty(style, name.replace(/-(\w)/g, (_, c) => c.toUpperCase()), access(name));
    }
    return Object.defineProperties(style, {
      cssText: { get: text, set(v) { map.clear(); for (const [k, x] of _declarations(String(v))) map.set(k, x); changed(); }, configurable: true },
      length: { get: () => map.size, configurable: true },
      parentRule: { get: () => d.rule, configurable: true },
      item: value((i) => [...map.keys()][i >>> 0] || ''),
      getPropertyValue: value((name) => map.get(String(name).toLowerCase()) || ''),
      getPropertyPriority: value(() => ''),
      setProperty: value((name, v) => { if (String(v)) map.set(String(name).toLowerCase(), String(v)); else map.delete(String(name).toLowerCase()); changed(); }),
      removeProperty: value((name) => { const old = map.get(String(name).toLowerCase()) || ''; map.delete(String(name).toLowerCase()); changed(); return old; })
    });
  }

  function _cssError(method, where, text, name) {
    return new G.DOMException("Failed to execute '" + method + "' on '" + where + "': " + text, name);
  }
  function _placeRule(d, rule, index) {
    const s = d.rule ? null : d, list = s ? s.list : _subRules(d);
    _splice.call(list, index, 0, rule);
    if (s) _sheetChanged(s, index, 0, [_ruleSource(_css.get(rule))]);
    else _ruleChanged(d);
  }
  // d: state of a sheet or of a rule with rules
  function _insertRule(d, text, index, where) {
    const list = d.rule ? _subRules(d) : _sheetRules(d, where), i = index >>> 0, items = _cssItems(text = String(text), !d.rule);
    if (i > list.length) throw _cssError('insertRule', where, 'The index provided (' + i + ') is larger than the maximum index (' + list.length + ').', 'IndexSizeError');
    const parent = d.rule || null, sheet = parent ? d.sheet : d.self, inStyle = parent && _inside(d, CSSStyleRule);
    let rule = items.length === 2 ? _parseRule(items[0], items[1], parent, sheet) : null;
    if (!rule && inStyle && items.length && items.every((x, k) => k % 2 === 0 || x === null)) rule = _newRule(CSSNestedDeclarations, '', text, parent, sheet);
    const type = rule && _css.get(rule).type;
    if (!rule || (type === CSSStyleRule && !inStyle && !_H.__brwsr_valid_selector(items[0])) || (type === CSSImportRule && d.constructed))
      throw _cssError('insertRule', where, "Failed to parse the rule '" + text + "'.", 'SyntaxError');
    if (type === CSSNamespaceRule && !parent && Array.prototype.some.call(list, (r) => { const t = _css.get(r).type; return t !== CSSImportRule && t !== CSSNamespaceRule; }))
      throw _cssError('insertRule', where, 'Namespace rules have to come before all others.', 'InvalidStateError');
    const early = (r) => { const t = _css.get(r).type; return t === CSSImportRule || t === CSSNamespaceRule || t === CSSLayerStatementRule; };
    if (((type === CSSImportRule || type === CSSNamespaceRule) && (parent || !Array.prototype.slice.call(list, 0, i).every(early))) ||
        (!early(rule) && i < list.length && _css.get(list[i]).type === CSSImportRule))
      throw _cssError('insertRule', where, 'The rule cannot be inserted at this place.', 'HierarchyRequestError');
    _placeRule(d, rule, i);
    return i;
  }
  function _deleteRule(d, index, where) {
    const list = d.rule ? _subRules(d) : _sheetRules(d, where), i = index >>> 0;
    if (i >= list.length) throw _cssError('deleteRule', where, 'The index provided (' + i + ') is larger than the maximum index (' + (list.length - 1) + ').', 'IndexSizeError');
    const gone = _css.get(_splice.call(list, i, 1)[0]);
    gone.parent = gone.sheet = null;
    if (d.rule) _ruleChanged(d);
    else _sheetChanged(d, i, 1, []);
  }

  class StyleSheet {
    get type() { return 'text/css'; }
    get href() { return _css.get(this).href; }
    get ownerNode() { const el = _css.get(this).owner; return el && _elementSheet(el) === this ? el : null; }
    get parentStyleSheet() { return null; }
    get title() { const el = this.ownerNode; return (el && _getAttribute(el, 'title')) || null; }
    get media() { return _css.get(this).media; }
    set media(v) { _css.get(this).media.mediaText = v; }
    get disabled() { return _css.get(this).disabled; }
    set disabled(v) {
      const s = _css.get(this);
      s.disabled = !!v;
      if (s.constructed) _sendState(s);
      else if (this.ownerNode) _H.__brwsr_sheet_disable(s.owner, s.disabled);
    }
  }
  // load: gives the text on first use
  function _newSheet(sheet, state) {
    const s = { self: sheet, list: null, owner: null, href: null, disabled: false, constructed: false, ...state };
    _css.set(sheet, s);
    return sheet;
  }
  function _sheetRules(s, where) {
    if (!s.list) {
      const text = s.load();
      if (text === null) throw new G.DOMException("Failed to read the 'cssRules' property from '" + (where || 'CSSStyleSheet') + "': Cannot access rules", 'SecurityError');
      s.list = _parseRules(text, null, s.self);
    }
    return s.list;
  }
  const _sheetSources = (s) => Array.prototype.map.call(s.list, (rule) => _ruleSource(_css.get(rule)));
  function _sheetChanged(s, index, removed, texts) {
    if (s.constructed) { _H.__brwsr_adopted_rules(s.number, index, removed, texts); return; }
    if (s.owner) {
      if (_css.get(s.owner) !== s.self) return; // the element has another sheet by now
      if (s.sent) _H.__brwsr_sheet_rules(s.owner, index, removed, texts);
      else { s.sent = true; _H.__brwsr_sheet_rules(s.owner, 0, -1, _sheetSources(s)); }
    }
  }
  _H.__brwsr_css_module = (text, baseURL) => { const s = new CSSStyleSheet({ baseURL }); s.replaceSync(text); return s; };
  class CSSStyleSheet extends StyleSheet {
    constructor(init) {
      super();
      const o = init || {};
      let media = o.media === undefined || o.media === null ? '' : String(o.media);
      _newSheet(this, { constructed: true, number: ++_sheetCount, disabled: !!o.disabled, load: () => '', media: _mediaList(() => media, (v) => { media = v; _sendState(_css.get(this)); }) });
    }
    get cssRules() { return _sheetRules(_css.get(this)); }
    get rules() { return this.cssRules; }
    get ownerRule() { return null; }
    insertRule(rule, index = 0) { _needRule(arguments); return _insertRule(_css.get(this), rule, index, 'CSSStyleSheet'); }
    deleteRule(index) { if (!arguments.length) throw new TypeError("Failed to execute 'deleteRule': 1 argument required, but only 0 present."); _deleteRule(_css.get(this), index, 'CSSStyleSheet'); }
    addRule(selector = 'undefined', style = 'undefined', index = this.cssRules.length) { this.insertRule(selector + '{' + style + '}', index); return -1; }
    removeRule(index = 0) { this.deleteRule(index); }
    replaceSync(text) {
      const s = _css.get(this);
      if (!s.constructed) throw _cssError('replaceSync', 'CSSStyleSheet', "Can't call replaceSync on non-constructed CSSStyleSheets.", 'NotAllowedError');
      s.list = _parseRules(String(text), null, this);
      const rest = Array.prototype.filter.call(s.list, (rule) => _css.get(rule).type !== CSSImportRule);
      if (rest.length < s.list.length) s.list = Object.setPrototypeOf(rest, CSSRuleList.prototype);
      _sheetChanged(s, 0, -1, _sheetSources(s));
    }
    replace(text) {
      try { this.replaceSync(text); return Promise.resolve(this); }
      catch (e) { return Promise.reject(e); }
    }
  }
  // The style engine keeps one copy of a constructed sheet for all who adopted it, as long as there are any
  const _adopted = new WeakMap(); // document or shadow root -> its sheets, and the list that scripts see
  let _sheetCount = 0;
  function _sendState(s) { return _H.__brwsr_adopted_state(s.number, s.media.mediaText, s.disabled); }
  function _adopt(node, list) {
    const states = list.map((sheet) => _css.get(sheet)), unknown = new Set(_H.__brwsr_adopt(node, states.map((s) => s.number)));
    for (const s of states) if (unknown.delete(s.number)) { _H.__brwsr_adopted_rules(s.number, 0, -1, _sheetSources({ list: _sheetRules(s) })); _sendState(s); }
  }
  function _adoptable(sheet) {
    const s = _css.get(sheet);
    if (!(sheet instanceof CSSStyleSheet) || !s) throw new TypeError("Failed to convert value to 'CSSStyleSheet'.");
    if (!s.constructed) throw new G.DOMException("Failed to set the 'adoptedStyleSheets' property: Can't adopt non-constructed stylesheets.", 'NotAllowedError');
    return sheet;
  }
  // Web IDL ObservableArray: a list that checks and tells what is put into it
  function _adoptedList(node, sheets) {
    return new Proxy(sheets, {
      set(list, key, value) {
        const index = typeof key === 'string' && String(key >>> 0) === key, old = list[key];
        if (index) { if (key >>> 0 > list.length) return false; _adoptable(value); }
        list[key] = value;
        if (index ? old !== value : key === 'length' && old !== value) _adopt(node, list);
        return true;
      },
      deleteProperty(list, key) {
        if (key >>> 0 !== list.length - 1) return !(key in list);
        list.length--;
        _adopt(node, list);
        return true;
      }
    });
  }
  const _adoptedOf = (node) => {
    let own = _adopted.get(node);
    if (!own) _adopted.set(node, own = { sheets: [] }), own.list = _adoptedList(node, own.sheets);
    return own;
  };
  for (const C of [Document, ShadowRoot]) Object.defineProperty(C.prototype, 'adoptedStyleSheets', {
    get() {
      if (!(this instanceof C) || this === C.prototype) throw new TypeError('Illegal invocation');
      return _adoptedOf(this).list;
    },
    set(sheets) {
      const next = Array.from(sheets, _adoptable), own = _adoptedOf(this).sheets;
      own.length = 0;
      for (const sheet of next) own.push(sheet);
      _adopt(this, own);
    },
    enumerable: true, configurable: true
  });

  // The sheet of a <style> or <link>, a new one when its text or address is another
  const _linkTexts = new Map();
  function _linkText(href) {
    let text = _linkTexts.get(href);
    if (text === undefined) {
      text = _H.__brwsr_fetch_css_text(href);
      if (typeof text !== 'string') text = _urlOrigin(href) === _originKey() ? '' : null;
      _linkTexts.set(href, text);
    }
    return text;
  }
  function _elementSheet(el) {
    const link = el.localName === 'link';
    if (link ? !/(^|\s)stylesheet(\s|$)/i.test(_getAttribute(el, 'rel') || '') || !_getAttribute(el, 'href') || _hasAttribute(el, 'disabled') : el.localName !== 'style') return null;
    if (!el.isConnected) return null;
    const source = link ? _getAttribute(el, 'href') : el.textContent, open = _H.__brwsr_sheet_open(el, source), old = _css.get(el);
    if (old && open) return old;
    const sheet = _newSheet(Object.create(CSSStyleSheet.prototype), {
      owner: el, href: link ? _urlOf(el, 'href') : null, sent: false, load: () => link ? _linkText(_css.get(sheet).href) : source,
      media: _mediaList(() => _getAttribute(el, 'media') || '', (v) => _setAttribute(el, 'media', v))
    });
    _css.set(el, sheet);
    return sheet;
  }
  const _sheetProp = { get() { return _elementSheet(this); }, enumerable: true, configurable: true };
  for (const C of [HTMLStyleElement, HTMLLinkElement]) Object.defineProperty(C.prototype, 'sheet', _sheetProp);

  for (const c of [MediaList, CSSRuleList, StyleSheet, CSSStyleSheet, CSSRule, CSSGroupingRule, CSSStyleRule, CSSNestedDeclarations, CSSConditionRule, CSSMediaRule, CSSSupportsRule,
                   CSSContainerRule, CSSLayerBlockRule, CSSLayerStatementRule, CSSScopeRule, CSSStartingStyleRule, CSSImportRule, CSSNamespaceRule, CSSFontFaceRule, CSSPageRule,
                   CSSCounterStyleRule, CSSPropertyRule, CSSKeyframesRule, CSSKeyframeRule])
    Object.defineProperty(G, c.name, { value: c, writable: true, configurable: true });
)JS"
