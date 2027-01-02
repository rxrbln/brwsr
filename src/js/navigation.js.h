// Navigation API (HTML 7.2.6): navigation, its entries and events
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
// A part of its own, loaded on first use; see regLazy() in js_engine.cc

R"JS(
(function(G, _H) {
  'use strict';
  const _own = _H.__brwsr_own_event, dispatch = _H.__brwsr_dispatch, place = _H.__brwsr_location;
  const AbortController = G.AbortController, DOMException = G.DOMException, then = Promise.prototype.then;
  const secret = {}, facts = new WeakMap(), W = {}; // facts: what the browser knows of an object of these classes
  const of = (o, C) => { const f = o instanceof C && facts.get(o); if (!f) throw new TypeError('Illegal invocation'); return f; };
  const made = (C, f) => { const o = new C(secret); facts.set(o, f); return o; };
  const check = (given, name) => { if (given[0] !== secret) throw new TypeError("Failed to construct '" + name + "': Illegal constructor"); };
  const isObject = (v) => (typeof v === 'object' && v !== null) || typeof v === 'function';
  const error = (name, message) => new DOMException(message, name);
  const promise = () => { const p = {}; p.promise = new Promise((resolve, reject) => { p.resolve = resolve; p.reject = reject; }); return p; };
  const handled = (p) => { then.call(p.promise, undefined, () => {}); return p; };
  const pack = _H.__brwsr_nav_pack, unpack = (v) => v === undefined ? undefined : _H.__brwsr_nav_unpack(v);
  const dictionary = (v, where) => {
    if (v !== undefined && v !== null && !isObject(v)) throw new TypeError(where + 'The provided value is not an object.');
    return v || {};
  };
  const oneOf = (v, values, where, type) => {
    if (v === undefined) return undefined;
    v = `${v}`;
    if (!values.includes(v)) throw new TypeError(where + "The provided value '" + v + "' is not a valid enum value of type " + type + '.');
    return v;
  };
  const callback = (v, where) => { if (v !== undefined && typeof v !== 'function') throw new TypeError(where + 'The given value is not a function.'); return v; };
  // All members of Web IDL can be listed
  const listed = (C) => {
    for (const name of Object.getOwnPropertyNames(C.prototype)) if (name !== 'constructor') Object.defineProperty(C.prototype, name, { enumerable: true });
    return W[C.name] = C;
  };

  let list = [], at = -1;
  let ongoing = null, tracker = null, transition = null;
  const upcoming = new Map(); // key -> tracker of a traversal that was asked for

  class NavigationHistoryEntry extends G.EventTarget {
    constructor(...given) { check(given, 'NavigationHistoryEntry'); super(); }
    get url() { return of(this, NavigationHistoryEntry).url; }
    get key() { return of(this, NavigationHistoryEntry).key; }
    get id() { return of(this, NavigationHistoryEntry).id; }
    get index() { of(this, NavigationHistoryEntry); return list.indexOf(this); }
    get sameDocument() { return of(this, NavigationHistoryEntry).same; }
    getState() { return unpack(of(this, NavigationHistoryEntry).packed); }
  }
  _H.__brwsr_handler_attributes(listed(NavigationHistoryEntry).prototype, ['dispose']);

  // Reads the entries of the browser again; those that are gone
  const read = () => {
    const now = _H.__brwsr_nav_entries(), known = new Map(list.map((e) => [facts.get(e).id, e])), next = [];
    for (let i = 1; i < now.length; i += 4) {
      const [key, id, url, same] = now.slice(i, i + 4), e = known.get(id);
      known.delete(id);
      if (e) { const f = facts.get(e); f.url = url; f.same = same; }
      next.push(e || made(NavigationHistoryEntry, { key, id, url, same, packed: _H.__brwsr_nav_state(id) }));
    }
    list = next;
    at = now[0];
    return [...known.values()];
  };
  const keep = (entry, packed) => {
    const f = facts.get(entry);
    f.packed = packed;
    _H.__brwsr_nav_set_state(f.id, packed);
  };

  class NavigationDestination {
    constructor(...given) { check(given, 'NavigationDestination'); }
    get url() { return of(this, NavigationDestination).url; }
    get key() { const { entry } = of(this, NavigationDestination); return entry ? entry.key : ''; }
    get id() { const { entry } = of(this, NavigationDestination); return entry ? entry.id : ''; }
    get index() { const { entry } = of(this, NavigationDestination); return entry ? entry.index : -1; }
    get sameDocument() { return of(this, NavigationDestination).same; }
    getState() { return unpack(of(this, NavigationDestination).packed); }
  }
  class NavigationTransition {
    constructor(...given) { check(given, 'NavigationTransition'); }
    get navigationType() { return of(this, NavigationTransition).kind; }
    get from() { return of(this, NavigationTransition).from; }
    get to() { return of(this, NavigationTransition).to; }
    get committed() { return of(this, NavigationTransition).committed.promise; }
    get finished() { return of(this, NavigationTransition).finished.promise; }
  }
  class NavigationActivation {
    constructor(...given) { check(given, 'NavigationActivation'); }
    get from() { return of(this, NavigationActivation).from; }
    get entry() { return of(this, NavigationActivation).entry; }
    get navigationType() { return of(this, NavigationActivation).kind; }
  }
  for (const C of [NavigationDestination, NavigationTransition, NavigationActivation]) listed(C);

  const kinds = ['push', 'replace', 'traverse', 'reload'], any = (v) => v, yes = (v) => !!v;
  const kindOf = (v) => oneOf(v, kinds, '', 'NavigationType');
  const instance = (C) => (v) => { if (!(v instanceof C)) throw new TypeError("Failed to convert value to '" + C.name + "'."); return v; };
  const orNull = (convert) => (v) => v === null ? null : convert(v);
  const Change = _H.__brwsr_event_class('NavigationCurrentEntryChangeEvent', { navigationType: [null, orNull(kindOf)], from: [null, instance(NavigationHistoryEntry), true] }, W);
  const NavigateEvent = _H.__brwsr_event_class('NavigateEvent', {
    navigationType: ['push', kindOf], destination: [null, instance(NavigationDestination), true], canIntercept: [false, yes], userInitiated: [false, yes], hashChange: [false, yes],
    signal: [null, instance(G.AbortSignal), true], formData: [null, orNull(instance(G.FormData))], downloadRequest: [null, orNull(String)], info: [undefined, any],
    hasUAVisualTransition: [false, yes], sourceElement: [null, orNull(instance(G.Element))]
  }, W);

  // "Perform shared checks" of 7.2.6.10.1
  const shared = (ev, where) => {
    if (!(ev instanceof NavigateEvent)) throw new TypeError('Illegal invocation');
    const s = facts.get(ev);
    if (!s || !ev.isTrusted) throw error('SecurityError', where + 'The event was not made by the browser.');
    if (ev.defaultPrevented) throw error('InvalidStateError', where + 'The event was canceled.');
    return s;
  };
  const steps = {
    intercept(options = undefined) {
      const where = "Failed to execute 'intercept' on 'NavigateEvent': ", o = dictionary(options, where);
      const focusReset = oneOf(o.focusReset, ['after-transition', 'manual'], where, 'NavigationFocusReset'), handler = callback(o.handler, where);
      const before = callback(o.precommitHandler, where), scroll = oneOf(o.scroll, ['after-transition', 'manual'], where, 'NavigationScrollBehavior');
      const s = shared(this, where);
      if (!this.canIntercept) throw error('SecurityError', where + "A navigation with URL '" + this.destination.url + "' cannot be intercepted.");
      if (!this.eventPhase) throw error('InvalidStateError', where + 'The event is not being dispatched.');
      if (before) {
        if (!this.cancelable) throw error('InvalidStateError', where + 'A navigation that cannot be canceled has no precommitHandler.');
        s.before.push(before);
      }
      s.phase = 'intercepted';
      if (handler) s.handlers.push(handler);
      if (focusReset) s.focusReset = focusReset;
      if (scroll) s.scroll = scroll;
    },
    scroll() {
      const where = "Failed to execute 'scroll' on 'NavigateEvent': ", s = shared(this, where);
      if (s.phase !== 'committed') throw error('InvalidStateError', where + 'The navigation is not committed or has scrolled already.');
      toPlace(s);
    }
  };
  for (const name of ['intercept', 'scroll']) Object.defineProperty(NavigateEvent.prototype, name, { value: steps[name], writable: true, enumerable: true, configurable: true });

  class NavigationPrecommitController {
    constructor(...given) { check(given, 'NavigationPrecommitController'); }
    redirect(url, options = undefined) {
      const ev = of(this, NavigationPrecommitController).ev, where = "Failed to execute 'redirect' on 'NavigationPrecommitController': ";
      if (!arguments.length) throw new TypeError(where + '1 argument required, but only 0 present.');
      url = `${url}`.toWellFormed();
      const o = dictionary(options, where), history = oneOf(o.history, ['auto', 'push', 'replace'], where, 'NavigationHistoryBehavior'), s = shared(ev, where);
      if (s.phase !== 'intercepted' || (s.kind !== 'push' && s.kind !== 'replace')) throw error('InvalidStateError', where + 'The navigation cannot be redirected.');
      const to = _H.__brwsr_url_parts(url, G.document.baseURI);
      if (!to) throw error('SyntaxError', where + "Invalid URL '" + url + "'.");
      if (!place.rewritable(to[0])) throw error('SecurityError', where + "The document cannot get the URL '" + to[0] + "'.");
      const dest = facts.get(s.dest);
      if (history === 'push' || history === 'replace') _H.__brwsr_event_set(ev, 'navigationType', s.kind = history);
      if (o.state !== undefined) {
        dest.packed = pack(o.state);
        if (tracker) tracker.packed = dest.packed;
      }
      dest.url = to[0];
      if (o.info !== undefined) _H.__brwsr_event_set(ev, 'info', o.info);
    }
    addHandler(handler) {
      const ev = of(this, NavigationPrecommitController).ev, where = "Failed to execute 'addHandler' on 'NavigationPrecommitController': ";
      if (typeof handler !== 'function') throw new TypeError(where + "parameter 1 is not of type 'Function'.");
      const s = shared(ev, where);
      if (s.phase !== 'intercepted') throw error('InvalidStateError', where + 'The navigation is committed.');
      s.handlers.push(handler);
    }
  }
  listed(NavigationPrecommitController);

  // --- What goes on: the tracker of a method call, the event and the transition of 7.2.6.8 ---
  const newTracker = (key, info, packed, pending) => ({ key, info, packed, pending, entry: null, committed: promise(), finished: handled(promise()) });
  const cleanUp = (t) => { if (tracker === t) tracker = null; else if (upcoming.get(t.key) === t) upcoming.delete(t.key); };
  const rejectTracker = (t, reason) => { t.committed.reject(reason); t.finished.reject(reason); cleanUp(t); };

  const abort = (s, reason) => {
    ongoing = null;
    s.aborted = true;
    s.control.abort(reason);
    const at = _H.__brwsr_nav_error_place(reason), t = tracker;
    if (t) rejectTracker(t, reason);
    dispatch.call(navigation, _own('ErrorEvent', 'navigateerror', { message: at[0], filename: at[1], lineno: at[2], colno: at[3], error: reason }));
    if (!transition) return;
    const { committed, finished } = facts.get(transition);
    committed.reject(reason);
    finished.reject(reason);
    transition = null;
  };
  const abortOngoing = () => {
    while (ongoing) { // its handlers may begin another one
      const s = ongoing;
      if (s.ev.eventPhase) _H.__brwsr_event_set(s.ev, 'defaultPrevented', true);
      abort(s, error('AbortError', 'The navigation was aborted.'));
    }
  };

  const toPlace = (s) => { s.phase = 'scrolled'; _H.__brwsr_nav_scroll(s.kind === 'traverse'); };
  const finish = (s, fulfilled) => {
    if (s.phase === 'intercepted') { s.phase = 'finished'; return; }
    if (s.phase === 'none') return;
    if (s.focusReset !== 'manual' && _H.__brwsr_nav_focus(false) === s.focused) _H.__brwsr_nav_focus(true);
    if (fulfilled && s.phase !== 'scrolled' && s.scroll !== 'manual') toPlace(s);
    s.phase = 'finished';
  };
  const fail = (s, reason) => {
    if (s.aborted) return;
    if (s.phase !== 'intercepted') finish(s, false);
    abort(s, reason);
  };
  // "Wait for all" of Web IDL with the results of these functions; one microtask longer, so that `committed` comes before navigatesuccess
  const waitAll = (calls, args, done, failed) => {
    let left = calls.length || 1, over = false;
    const results = calls.map((f) => { try { return Promise.resolve(f(...args)); } catch (e) { return Promise.reject(e); } });
    for (const p of results.length ? results : [Promise.resolve()])
      then.call(p, () => { if (!--left && !over) then.call(Promise.resolve(), done); }, (reason) => { if (!over) { over = true; then.call(Promise.resolve(), () => failed(reason)); } });
  };
  const runHandlers = (s, t) => waitAll(s.handlers, [], () => {
    if (s.aborted) return;
    ongoing = null;
    finish(s, true);
    if (t) { t.finished.resolve(t.entry); cleanUp(t); }
    dispatch.call(navigation, _own('Event', 'navigatesuccess', {}));
    if (transition) facts.get(transition).finished.resolve();
    transition = null;
  }, (reason) => fail(s, reason));

  // "Update the navigation API entries for a same-document navigation": the browser shows another entry
  const moved = (kind) => {
    const from = list[at], gone = read(), t = tracker, s = ongoing, entry = list[at];
    if (!entry || !from) return;
    if (t) {
      t.entry = entry;
      if (kind !== 'traverse') keep(entry, t.packed);
      t.committed.resolve(entry);
    }
    dispatch.call(navigation, _own('NavigationCurrentEntryChangeEvent', 'currententrychange', { navigationType: kind, from }, Change));
    for (const e of gone) dispatch.call(e, _own('Event', 'dispose', {}));
    if (s) runHandlers(s, t);
  };
  const commit = (s) => {
    if (s.aborted) return;
    s.phase = 'committed';
    const dest = facts.get(s.dest);
    if (s.kind === 'traverse') { if (s.waited) _H.__brwsr_nav_traverse(dest.entry.key, true); }
    else if (s.kind === 'reload') moved('reload');
    else if (place.change(dest.url, s.classic, s.kind === 'replace')) moved(s.kind);
    if (transition) facts.get(transition).committed.resolve();
  };

  // The inner algorithm of 7.2.6.10.4. 0: nothing more to do, 1: the browser goes on, 2: it goes to the entry, and a handler takes over from there
  const fire = (kind, dest, how, t) => {
    if (dest.entry && (t = upcoming.get(dest.entry.key) || null)) upcoming.delete(t.key);
    if (t) { tracker = t; t.pending = false; }
    const control = new AbortController(), plain = (url) => url.replace(/#.*$/s, ''), hash = (url) => /#.*$/s.exec(url), here = place.href(), destination = made(NavigationDestination, dest);
    const ev = _own('NavigateEvent', 'navigate', {
      navigationType: kind, destination, canIntercept: place.rewritable(dest.url) && (dest.same || kind !== 'traverse'),
      cancelable: kind !== 'traverse' || (dest.same && (!how.browser || _H.__brwsr_nav_user(false))),
      downloadRequest: how.download === undefined ? null : how.download, info: t ? t.info : undefined, sourceElement: how.source || null, signal: control.signal,
      hashChange: !how.pushed && dest.same && plain(dest.url) === plain(here) && `${hash(dest.url)}` !== `${hash(here)}`,
      userInitiated: !!how.user, formData: how.form || null
    }, NavigateEvent);
    const s = ongoing = { ev, kind, control, dest: destination, classic: how.pushed ? how.classic : null, phase: 'none', handlers: [], before: [], aborted: false, focused: _H.__brwsr_nav_focus(false) };
    facts.set(ev, s);
    dispatch.call(navigation, ev);
    if (ev.defaultPrevented) {
      if (kind === 'traverse') _H.__brwsr_nav_user(true);
      if (!s.aborted) abort(s, error('AbortError', 'The navigation was canceled.'));
      return 0;
    }
    if (s.phase === 'none') return 1;
    transition = made(NavigationTransition, { kind, from: list[at], to: destination, committed: handled(promise()), finished: handled(promise()) });
    if (!s.before.length) {
      commit(s);
      return kind === 'traverse' ? 2 : 0;
    }
    s.waited = true;
    waitAll(s.before, [made(NavigationPrecommitController, { ev })], () => commit(s), (reason) => fail(s, reason));
    return 0;
  };
  // A navigation of this document that is no traversal; false: not by the browser
  const before = (kind, url, same, how = {}) => {
    abortOngoing();
    const t = how.tracker || null;
    if (at < 0) { if (t) t.pending = false; return true; }
    return !!fire(kind, { url, entry: null, same, packed: kind === 'reload' && !t ? facts.get(list[at]).packed : how.packed }, how, t);
  };

  // --- navigation ---
  const early = (reason) => ({ committed: Promise.reject(reason), finished: handled({ promise: Promise.reject(reason) }).promise });
  const answer = (t) => t.pending ? early(error('AbortError', 'The navigation was aborted.')) : { committed: t.committed.promise, finished: t.finished.promise };
  const self = (o) => { if (o !== navigation) throw new TypeError('Illegal invocation'); };
  const leaving = () => error('InvalidStateError', 'The document is being unloaded.');
  const travel = (key, o) => {
    if (_H.__brwsr_nav_busy()) return early(leaving());
    if (list[at].key === key) return { committed: Promise.resolve(list[at]), finished: Promise.resolve(list[at]) };
    let t = upcoming.get(key);
    if (!t) {
      upcoming.set(key, t = newTracker(key, o.info, undefined, false));
      _H.__brwsr_nav_traverse(key, false);
    }
    return answer(t);
  };
  class Navigation extends G.EventTarget {
    constructor(...given) { check(given, 'Navigation'); super(); }
    get currentEntry() { self(this); return list[at] || null; }
    get transition() { self(this); return transition; }
    get activation() { self(this); return activation; }
    get canGoBack() { self(this); return at > 0; }
    get canGoForward() { self(this); return at >= 0 && at < list.length - 1; }
    entries() { self(this); return list.slice(); }
    updateCurrentEntry(options) {
      const where = "Failed to execute 'updateCurrentEntry' on 'Navigation': ";
      self(this);
      if (!arguments.length) throw new TypeError(where + '1 argument required, but only 0 present.');
      const { state } = dictionary(options, where), entry = list[at];
      if (state === undefined) throw new TypeError(where + "Failed to read the 'state' property from 'NavigationUpdateCurrentEntryOptions': Required member is undefined.");
      if (!entry) throw error('InvalidStateError', where + 'The document has no entry.');
      keep(entry, pack(state));
      dispatch.call(navigation, _own('NavigationCurrentEntryChangeEvent', 'currententrychange', { navigationType: null, from: entry }, Change));
    }
    navigate(url, options = undefined) {
      const where = "Failed to execute 'navigate' on 'Navigation': ";
      self(this);
      if (!arguments.length) throw new TypeError(where + '1 argument required, but only 0 present.');
      url = `${url}`.toWellFormed();
      const o = dictionary(options, where), { info } = o, history = oneOf(o.history, ['auto', 'push', 'replace'], where, 'NavigationHistoryBehavior'), { state } = o;
      const to = _H.__brwsr_url_parts(url, G.document.baseURI);
      if (!to) return early(error('SyntaxError', where + "Invalid URL '" + url + "'."));
      if (to[1] === 'javascript:') return early(error('NotSupportedError', where + 'javascript: URLs are not supported.'));
      if (history === 'push' && at < 0 && place.href() === 'about:blank') return early(error('NotSupportedError', where + 'This document can only be replaced.'));
      let packed;
      try { packed = pack(state); } catch (e) { return early(e); }
      if (_H.__brwsr_nav_busy()) return early(leaving());
      const t = newTracker(null, info, packed, at >= 0);
      place.go(to[0], history === 'replace', { push: history === 'push', tracker: t, packed });
      return answer(t);
    }
    reload(options = undefined) {
      self(this);
      const { info, state } = dictionary(options, "Failed to execute 'reload' on 'Navigation': ");
      let packed = list[at] && facts.get(list[at]).packed;
      if (state !== undefined) try { packed = pack(state); } catch (e) { return early(e); }
      if (_H.__brwsr_nav_busy()) return early(leaving());
      const t = newTracker(null, info, packed, at >= 0);
      place.reload({ tracker: t, packed });
      return answer(t);
    }
    traverseTo(key, options = undefined) {
      const where = "Failed to execute 'traverseTo' on 'Navigation': ";
      self(this);
      if (!arguments.length) throw new TypeError(where + '1 argument required, but only 0 present.');
      key = `${key}`;
      const o = dictionary(options, where);
      return list.some((e) => facts.get(e).key === key) ? travel(key, o) : early(error('InvalidStateError', where + 'Invalid key.'));
    }
    back(options = undefined) {
      self(this);
      const where = "Failed to execute 'back' on 'Navigation': ", o = dictionary(options, where);
      return at > 0 ? travel(facts.get(list[at - 1]).key, o) : early(error('InvalidStateError', where + 'Cannot go back.'));
    }
    forward(options = undefined) {
      self(this);
      const where = "Failed to execute 'forward' on 'Navigation': ", o = dictionary(options, where);
      return at >= 0 && at < list.length - 1 ? travel(facts.get(list[at + 1]).key, o) : early(error('InvalidStateError', where + 'Cannot go forward.'));
    }
  }
  _H.__brwsr_handler_attributes(listed(Navigation).prototype, ['navigate', 'navigatesuccess', 'navigateerror', 'currententrychange']);
  const navigation = W.navigation = new Navigation(secret);

  read();
  const arrived = at < 0 ? null : _H.__brwsr_nav_activation(); // [type, key, id, address, whether it is of this document, state] with five more for the one before
  const known = (i) => arrived[i] === undefined ? null
    : list.find((e) => facts.get(e).id === arrived[i + 1]) || made(NavigationHistoryEntry, { key: arrived[i], id: arrived[i + 1], url: arrived[i + 2], same: arrived[i + 3], packed: arrived[i + 4] });
  const activation = arrived && made(NavigationActivation, { kind: arrived[0], entry: known(1), from: known(6) });

  _H.__brwsr_use_navigation({ before, moved, stop: abortOngoing });
  // (address, replaces, element, by the user, file name of a download or null, entries of a form or null): false if a script stopped or took it
  _H.__brwsr_navigation_asks = (url, replace, source, user, download, entries) => {
    const how = { source, user };
    if (download !== null) how.download = download;
    if (entries) {
      how.form = new G.FormData();
      for (let i = 0; i < entries.length; i += 4)
        how.form.append(entries[i], entries[i + 2] === null ? entries[i + 1] : new G.File([entries[i + 1]], entries[i + 2], { type: entries[i + 3] }));
    }
    return before(replace ? 'replace' : 'push', url, false, how);
  };
  _H.__brwsr_navigation_travels = (key, url, same, browser) => {
    abortOngoing();
    if (at < 0) return 1;
    const entry = list.find((e) => facts.get(e).key === key) || null;
    return fire('traverse', { url, entry, same, packed: entry ? facts.get(entry).packed : undefined }, { user: browser, browser }, null);
  };
  _H.__brwsr_navigation_failed = (key, name) => { const t = upcoming.get(key); if (t) rejectTracker(t, error(name, 'The traversal did not take place.')); };
  Object.assign(G, W);
})(globalThis, this);
)JS"
