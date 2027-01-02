// Text tracks of media elements (HTML 4.8.11.11) and WebVTT: TextTrack, VTTCue, <track> and when their cues show
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
// A part of its own, loaded on first use; see regLazy() in js_engine.cc

R"JS(
(function(G, _H) {
  'use strict';
  const _own = _H.__brwsr_own_event, _handlers = _H.__brwsr_handlers, _sys = _H.__brwsr_sys, secret = {};
  const op = (el, name, arg) => _H.__brwsr_media_op(el, name, arg === undefined ? '' : String(arg));
  const task = (run) => { _sys.setTimeout(run, 0); };
  const fail = (name) => { throw new TypeError("Failed to construct '" + name + "': Illegal constructor"); };
  // A list whose members are found by number: what scripts get is the proxy, and `this` in its methods, too
  const listed = new WeakMap(), numberOf = (key) => typeof key === 'string' && /^(0|[1-9][0-9]*)$/.test(key) ? +key : -1;
  const member = (of, i) => i < of().length ? { value: of()[i], writable: false, enumerable: true, configurable: true } : undefined;
  const indexed = (o, of) => {
    const list = new Proxy(o, {
      get(t, key, self) { const i = numberOf(key); return i >= 0 ? of()[i] : Reflect.get(t, key, self); },
      has(t, key) { const i = numberOf(key); return i >= 0 ? i < of().length : key in t; },
      ownKeys(t) { return [...of().keys()].map(String).concat(Reflect.ownKeys(t)); },
      getOwnPropertyDescriptor(t, key) { const i = numberOf(key); return i >= 0 ? member(of, i) : Reflect.getOwnPropertyDescriptor(t, key); }
    });
    listed.set(list, of);
    return list;
  };

  // --- Cues
  const cues = new WeakMap(); // what is known of a cue: its track, its number and whether it is active
  let lastCue = 0;
  const cueNumber = (v, name, type, last) => {
    v = +v;
    if (Number.isNaN(v) || !(Number.isFinite(v) || (last && v === Infinity))) throw new TypeError(`Failed to ${type ? `set the '${name}' property on '${type}'` : `construct 'VTTCue'`}: The provided double value is non-finite.`);
    return v;
  };
  const changed = (cue) => { const track = cues.get(cue).track; if (track) arrange(track); };
  class TextTrackCue extends G.EventTarget {
    #id = ''; #start; #end; #pause = false;
    constructor(key, start, end) {
      if (key !== secret) fail('TextTrackCue');
      super();
      this.#start = start;
      this.#end = end;
      cues.set(this, { track: null, number: ++lastCue, active: false });
    }
    get track() { return cues.get(this).track; }
    get id() { return this.#id; }
    set id(v) { this.#id = `${v}`; }
    get startTime() { return this.#start; }
    set startTime(v) { this.#start = cueNumber(v, 'startTime', 'TextTrackCue'); changed(this); }
    get endTime() { return this.#end; }
    set endTime(v) { this.#end = cueNumber(v, 'endTime', 'TextTrackCue', true); changed(this); }
    get pauseOnExit() { return this.#pause; }
    set pauseOnExit(v) { this.#pause = !!v; }
  }
  _handlers(TextTrackCue, 'enter exit');
  const among = (words) => (v, old) => words.includes(v = `${v}`) ? v : old; // another word changes nothing
  const percent = (name) => (v) => {
    v = cueNumber(v, name, 'VTTCue');
    if (v < 0 || v > 100) throw new G.DOMException(`Failed to set the '${name}' property on 'VTTCue': The value provided (${v}) is outside the range [0, 100].`, 'IndexSizeError');
    return v;
  };
  class VTTCue extends TextTrackCue {
    constructor(start, end, text) {
      if (arguments.length < 3) throw new TypeError(`Failed to construct 'VTTCue': 3 arguments required, but only ${arguments.length} present.`);
      super(secret, cueNumber(start), cueNumber(end, '', '', true));
      cues.get(this).set = { vertical: '', snapToLines: true, line: 'auto', lineAlign: 'start', position: 'auto', positionAlign: 'auto', size: 100, align: 'center', text: `${text}`, region: null };
    }
    getCueAsHTML() { return cueContent(this); }
  }
  for (const [name, convert] of Object.entries({
    region: (v) => { if (v !== null) throw new TypeError("Failed to set the 'region' property on 'VTTCue': Failed to convert value to 'VTTRegion'."); return v; },
    vertical: among(['', 'rl', 'lr']), snapToLines: Boolean, line: (v) => v === 'auto' ? v : cueNumber(v, 'line', 'VTTCue'), lineAlign: among(['start', 'center', 'end']),
    position: (v) => v === 'auto' ? v : percent('position')(v), positionAlign: among(['line-left', 'center', 'line-right', 'auto']),
    size: percent('size'), align: among(['start', 'center', 'end', 'left', 'right']), text: String
  })) Object.defineProperty(VTTCue.prototype, name, {
    get() { return cues.get(this).set[name]; },
    set(v) { const s = cues.get(this).set; s[name] = convert(v, s[name]); changed(this); },
    enumerable: true, configurable: true
  });

  // --- Lists and tracks
  class TextTrackCueList {
    constructor(key, of) {
      if (key !== secret) fail('TextTrackCueList');
      return indexed(this, of);
    }
    get length() { return listed.get(this)().length; }
    getCueById(id) { id = `${id}`; return id ? listed.get(this)().find((c) => c.id === id) || null : null; }
    [Symbol.iterator]() { return listed.get(this)()[Symbol.iterator](); }
  }
  const tracks = new WeakMap(); // what is known of a track
  const kinds = ['subtitles', 'captions', 'descriptions', 'chapters', 'metadata'];
  const inOrder = (a, b) => a.startTime - b.startTime || b.endTime - a.endTime || cues.get(a).number - cues.get(b).number;
  const isOn = (s) => s.mode !== 'disabled';
  class TextTrack extends G.EventTarget {
    constructor(key, state) {
      if (key !== secret) fail('TextTrack');
      super();
      const s = { id: '', mode: 'disabled', cues: [], media: null, element: null, ...state };
      s.list = new TextTrackCueList(secret, () => s.cues);
      s.active = new TextTrackCueList(secret, () => s.cues.filter((c) => cues.get(c).active));
      tracks.set(this, s);
    }
    get kind() { const s = tracks.get(this); return s.element ? s.element.kind : s.kind; }
    get label() { const s = tracks.get(this); return s.element ? s.element.label : s.label; }
    get language() { const s = tracks.get(this); return s.element ? s.element.srclang : s.language; }
    get id() { const s = tracks.get(this); return s.element ? s.element.id : s.id; }
    get inBandMetadataTrackDispatchType() { return ''; }
    get mode() { return tracks.get(this).mode; }
    set mode(v) {
      const s = tracks.get(this);
      if (!['disabled', 'hidden', 'showing'].includes(v = `${v}`) || v === s.mode) return;
      s.mode = v;
      if (!isOn(s)) for (const c of s.cues) cues.get(c).active = false;
      if (s.element) load(s.element);
      if (s.media) listChanged(s.media);
      arrange(this);
    }
    get cues() { const s = tracks.get(this); return isOn(s) ? s.list : null; }
    get activeCues() { const s = tracks.get(this); return isOn(s) ? s.active : null; }
    addCue(cue) {
      const c = cues.get(cue), s = tracks.get(this);
      if (!c) throw new TypeError("Failed to execute 'addCue' on 'TextTrack': parameter 1 is not of type 'TextTrackCue'.");
      if (c.track) c.track.removeCue(cue);
      c.track = this;
      s.cues.push(cue);
      arrange(this);
    }
    removeCue(cue) {
      const c = cues.get(cue), s = tracks.get(this);
      if (!c) throw new TypeError("Failed to execute 'removeCue' on 'TextTrack': parameter 1 is not of type 'TextTrackCue'.");
      if (c.track !== this) throw new G.DOMException("Failed to execute 'removeCue' on 'TextTrack': The specified cue is not listed in the TextTrack's list of cues.", 'NotFoundError');
      c.track = null;
      c.active = false;
      s.cues.splice(s.cues.indexOf(cue), 1);
      arrange(this);
    }
  }
  _handlers(TextTrack, 'cuechange');
  // The cues of a track or its mode are others now
  function arrange(track) {
    const s = tracks.get(track);
    s.cues.sort(inOrder);
    if (!s.media) return;
    const m = lists.get(s.media);
    op(s.media, 'watchCues', m.all.some((t) => isOn(tracks.get(t))) ? '1' : '0');
    if (!m.due) { m.due = true; task(() => { m.due = false; march(s.media, m.at, true); }); }
  }
  const lists = new WeakMap(); // media element -> what is known of its tracks
  class TextTrackList extends G.EventTarget {
    constructor(key, of) {
      if (key !== secret) fail('TextTrackList');
      super();
      listed.set(this, of);
    }
    get length() { return listed.get(this)().length; }
    getTrackById(id) { id = `${id}`; return listed.get(this)().find((t) => t.id === id) || null; }
    [Symbol.iterator]() { return listed.get(this)()[Symbol.iterator](); }
  }
  _handlers(TextTrackList, 'change addtrack removetrack');
  _H.__brwsr_event_class('TrackEvent', { track: [null, (v) => v] });
  const listOf = (media) => {
    let m = lists.get(media);
    if (!m) {
      lists.set(media, m = { all: [], due: false, telling: false, at: 0 });
      m.list = new TextTrackList(secret, () => sync(media).all);
    }
    return m;
  };
  // This list has its members as properties: a proxy has no listeners
  const show = (m) => {
    const has = Object.keys(m.list).filter((key) => numberOf(key) >= 0).length;
    for (let i = m.all.length; i < has; ++i) delete m.list[i];
    m.all.forEach((value, i) => { if (m.list[i] !== value) Object.defineProperty(m.list, i, { value, writable: false, enumerable: true, configurable: true }); });
  };
  const listChanged = (media) => {
    const m = lists.get(media);
    if (m.telling) return;
    m.telling = true;
    task(() => { m.telling = false; m.list.dispatchEvent(_own('Event', 'change')); });
  };
  const tell = (media, type, track) => task(() => listOf(media).list.dispatchEvent(_own('TrackEvent', type, { track })));

  // --- <track>
  const elements = new WeakMap(); // element -> its track, how far it is and which load is the last
  const ofElement = (el) => {
    let e = elements.get(el);
    if (!e) elements.set(el, e = { track: new TextTrack(secret, { element: el }), ready: 0, load: 0, src: null });
    return e;
  };
  const load = (el) => {
    const e = ofElement(el), s = tracks.get(e.track), src = el.getAttribute('src') ? el.src : '';
    if (!isOn(s) || !s.media || e.src === src) return;
    const number = ++e.load, ends = (ready, type) => { if (number === e.load) { e.ready = ready; el.dispatchEvent(_own('Event', type)); } };
    for (const c of [...s.cues]) e.track.removeCue(c);
    e.src = src;
    if (!src) return task(() => ends(3, 'error'));
    e.ready = 1;
    const cors = s.media.getAttribute('crossorigin');
    _sys.fetch(src, cors === null ? { mode: 'same-origin' } : { mode: 'cors', credentials: cors.trim().toLowerCase() === 'use-credentials' ? 'include' : 'same-origin' })
      .then((r) => { if (!r.ok) throw new TypeError('No file'); return r.text(); })
      .then((text) => {
        if (number !== e.load) return;
        const list = parseFile(text);
        if (!list) throw new TypeError('No WebVTT');
        for (const c of list) e.track.addCue(c);
        task(() => ends(2, 'load'));
      }).catch(() => task(() => ends(3, 'error')));
  };
  // The <track> children come first in the list, in their order, then those of addTextTrack()
  const sync = (media) => {
    const m = listOf(media), now = [...media.children].filter((c) => c.localName === 'track').map((c) => ofElement(c).track), before = m.all.filter((t) => tracks.get(t).element);
    const fresh = now.filter((t) => !before.includes(t)), gone = before.filter((t) => !now.includes(t));
    m.all = [...now, ...m.all.filter((t) => !tracks.get(t).element)];
    show(m);
    for (const t of gone) { tracks.get(t).media = null; tell(media, 'removetrack', t); }
    for (const t of fresh) { tracks.get(t).media = media; tell(media, 'addtrack', t); }
    return m;
  };
  // "Honor user preferences for automatic text track selection": the first with `default` of each group
  const choose = (media) => {
    const m = sync(media), fresh = m.all.map((t) => [t, tracks.get(t)]).filter(([, s]) => s.element && !s.chosen);
    for (const group of [['subtitles', 'captions'], ['descriptions'], ['chapters'], ['metadata']]) {
      for (const [t, s] of fresh) {
        if (!group.includes(t.kind) || s.mode !== 'disabled' || !s.element.default) continue;
        if (group[0] === 'metadata') t.mode = 'hidden';
        else if (!m.all.some((o) => group.includes(o.kind) && tracks.get(o).mode === 'showing')) t.mode = group[0] === 'chapters' ? 'hidden' : 'showing';
      }
    }
    for (const [, s] of fresh) { s.chosen = true; load(s.element); }
  };
  _H.__brwsr_track_changed = (el) => {
    if (el.localName !== 'track') return lists.has(el) && choose(el); // the media element that one has left
    if (!el.parentNode || !(el.parentNode instanceof G.HTMLMediaElement)) return;
    choose(el.parentNode);
    load(el);
  };
  _H.__brwsr_text_tracks = {
    of: (media) => sync(media).list,
    track: (el) => ofElement(el).track, ready: (el) => ofElement(el).ready,
    add(media, kind, label = '', language = '') {
      if (!kinds.includes(kind = `${kind}`)) throw new TypeError(`Failed to execute 'addTextTrack' on 'HTMLMediaElement': The provided value '${kind}' is not a valid enum value of type TextTrackKind.`);
      const track = new TextTrack(secret, { kind, label: `${label}`, language: `${language}`, mode: 'hidden', media }), m = sync(media);
      m.all.push(track);
      show(m);
      tell(media, 'addtrack', track);
      arrange(track);
      return track;
    }
  };

  // --- "Time marches on": `still` if only the cues have changed
  const march = _H.__brwsr_time_marches = (media, now, still) => {
    const m = lists.get(media), before = m.at;
    if (!m || op(media, 'hasShown') !== '1') return;
    now = +op(media, 'getCurrentTime');
    m.at = now;
    const events = [], heard = new Set(), passed = !still && now > before && now - before < 1;
    for (const track of m.all) {
      const s = tracks.get(track);
      if (isOn(s)) for (const cue of s.cues) {
        const c = cues.get(cue), is = cue.startTime <= now && cue.endTime > now, missed = passed && !is && !c.active && cue.startTime >= before && cue.endTime <= now;
        if (is === c.active && !missed) continue;
        if (is || missed) events.push([cue.startTime, 0, cue, 'enter']);
        if (!is) events.push([missed ? Math.max(cue.startTime, cue.endTime) : cue.endTime, 1, cue, 'exit']);
        c.active = is;
        heard.add(track);
      }
    }
    events.sort((a, b) => a[0] - b[0] || a[1] - b[1] || inOrder(a[2], b[2]));
    if (events.some(([, , cue, type]) => type === 'exit' && cue.pauseOnExit) && !still) op(media, 'pause');
    for (const [, , cue, type] of events) cue.dispatchEvent(_own('Event', type));
    for (const track of m.all) if (heard.has(track)) {
      track.dispatchEvent(_own('Event', 'cuechange'));
      const el = tracks.get(track).element;
      if (el) el.dispatchEvent(_own('Event', 'cuechange'));
    }
    const shown = m.all.filter((t) => tracks.get(t).mode === 'showing' && /^(subtitles|captions)$/.test(t.kind)).flatMap((t) => tracks.get(t).cues.filter((c) => cues.get(c).active));
    op(media, 'setCaptions', shown.map((c) => plainText(c)).join('\n'));
  };

  // --- WebVTT 4
  const timeOf = (text) => {
    const m = /^(?:(\d{2,}):)?([0-5]\d):([0-5]\d)\.(\d{3})$/.exec(text);
    return m ? (m[1] || 0) * 3600 + +m[2] * 60 + +m[3] + m[4] / 1000 : NaN;
  };
  const percentage = (text) => { const m = /^(\d+(?:\.\d+)?)%$/.exec(text); return m && +m[1] <= 100 ? +m[1] : NaN; };
  const settings = (cue, text) => {
    for (const part of text.split(/[ \t]+/)) {
      const at = part.indexOf(':'), name = part.slice(0, at), value = part.slice(at + 1);
      if (at < 1 || !value) continue;
      const [first, align, more] = value.split(','), n = percentage(first);
      if (more !== undefined) continue;
      if (name === 'vertical' && (value === 'rl' || value === 'lr')) cue.vertical = value;
      else if (name === 'line' && (align === undefined || /^(start|center|end)$/.test(align))) {
        if (!Number.isNaN(n)) { cue.line = n; cue.snapToLines = false; }
        else if (/^-?\d+$/.test(first)) { cue.line = +first; cue.snapToLines = true; }
        else continue;
        if (align) cue.lineAlign = align;
      } else if (name === 'position' && !Number.isNaN(n) && (align === undefined || /^(line-left|center|line-right)$/.test(align))) {
        cue.position = n;
        if (align) cue.positionAlign = align;
      } else if (name === 'size' && !Number.isNaN(percentage(value))) cue.size = percentage(value);
      else if (name === 'align') cue.align = value;
    }
  };
  // The cues of a file, null if it is none
  const parseFile = (text) => {
    const lines = text.replace(/^\uFEFF/, '').replace(/\0/g, '\uFFFD').split(/\r\n|\n|\r/), out = [];
    if (!/^WEBVTT(?:[ \t]|$)/.test(lines[0])) return null;
    let i = 1;
    while (i < lines.length && lines[i] && !lines[i].includes('-->')) ++i; // the header
    while (i < lines.length) {
      if (!lines[i]) { ++i; continue; }
      let id = '', cue = null;
      if (!lines[i].includes('-->')) {
        id = lines[i++];
        if (i >= lines.length || !lines[i].includes('-->')) { // a comment, a style or nothing
          while (i < lines.length && lines[i] && !lines[i].includes('-->')) ++i;
          if (i >= lines.length || !lines[i]) continue;
          id = '';
        }
      }
      const m = /^[ \t]*(\S+?)[ \t]*-->[ \t]*(\S+)(.*)$/.exec(lines[i++]), start = m ? timeOf(m[1]) : NaN, end = m ? timeOf(m[2]) : NaN;
      if (!Number.isNaN(start) && !Number.isNaN(end)) {
        cue = new VTTCue(start, end, '');
        cue.id = id;
        settings(cue, m[3].trim());
      }
      const body = [];
      while (i < lines.length && lines[i] && !lines[i].includes('-->')) body.push(lines[i++]);
      if (cue) { cue.text = body.join('\n'); out.push(cue); }
    }
    return out;
  };
  const decoded = (doc, text) => {
    if (!text.includes('&')) return text;
    const t = doc.createElement('textarea');
    t.innerHTML = text.replace(/</g, '&lt;');
    return t.value;
  };
  const cueContent = (cue) => {
    const doc = G.document, root = doc.createDocumentFragment(), tags = { c: 'span', i: 'i', b: 'b', u: 'u', ruby: 'ruby', rt: 'rt', v: 'span', lang: 'span' };
    let at = root; const open = [], languages = [];
    for (const [, tag, text] of cue.text.matchAll(/<([^>]*)(?:>|$)|([^<]+)/g)) {
      if (text !== undefined) { at.append(decoded(doc, text)); continue; }
      if (/^\d/.test(tag)) { const time = timeOf(tag); if (!Number.isNaN(time)) at.append(doc.createProcessingInstruction('timestamp', stamp(time))); continue; }
      if (tag[0] === '/') {
        const name = tag.slice(1), last = open[open.length - 1];
        const ends = last === name ? 1 : name === 'ruby' && last === 'rt' ? 2 : 0;
        for (let n = ends; n--;) { at = at.parentNode; if (open.pop() === 'lang') languages.pop(); }
        continue;
      }
      const m = /^([^\s.]*)((?:\.[^\s.]*)*)(?:\s+([^]*))?$/.exec(tag), name = m && m[1];
      if (!m || !Object.hasOwn(tags, name) || (name === 'rt' && open[open.length - 1] !== 'ruby')) continue;
      const el = doc.createElement(tags[name]), note = decoded(doc, (m[3] || '').trim().replace(/\s+/g, ' ')), classes = m[2].split('.').filter(Boolean).join(' ');
      if (name === 'v') el.title = note;
      if (name === 'lang') { languages.push(note); el.lang = note; } else if (languages.length && name === 'v') el.lang = languages[languages.length - 1];
      if (classes) el.className = classes;
      at.append(el);
      at = el;
      open.push(name);
    }
    return root;
  };
  const stamp = (t) => [t / 3600, t / 60 % 60, t % 60].map((v) => String(Math.floor(v + 1e-9)).padStart(2, '0')).join(':') + '.' + String(Math.round(t * 1000) % 1000).padStart(3, '0');
  const plainText = (cue) => cueContent(cue).textContent;

  Object.assign(G, { TextTrack, TextTrackCue, VTTCue, TextTrackCueList, TextTrackList });
})(globalThis, this);
)JS"
