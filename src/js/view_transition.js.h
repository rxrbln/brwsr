// CSS View Transitions: the phases and promises; browser/view_transition.cc has the pictures and the pseudo-elements
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

R"JS(
    const _moveAsk = { capture: 0, activate: 1, step: 2, clear: 3 }; // JsEngine::TransitionAsk
    const _moveGoes = 1, _moveDone = 2;                             // JsEngine::TransitionAnswer
    const _moves = new WeakMap();      // what is behind a ViewTransition
    const _moveOf = new Map();         // the "active view transition" of each document
    const _moveWaitMs = 4000;          // for the callback
    const _moveFault = (name, why) => new G.DOMException('Transition was ' + why, name);
    const _moveInvalid = () => _moveFault('InvalidStateError', 'aborted because of invalid state');
    // Frames are wanted as long as one waits for its picture or moves
    const _moveFrames = () => _H.__brwsr_transition_frames([..._moveOf.values()].some((m) => m.phase === 'capture' || m.phase === 'moves'));
    const _moveLater = (m, run) => _sys.setTimeout(() => run(m), 0);
    const _movePromise = () => { const p = {}; p.promise = new Promise((resolve, reject) => { p.resolve = resolve; p.reject = reject; }); return p; };
    const _moveTypes = (m) => { if (_moveOf.get(m.doc) === m) _H.__brwsr_transition_types(m.doc, [...m.types]); };

    class ViewTransitionTypeSet {
      constructor(key) { if (key !== _moves) throw new TypeError("Failed to construct 'ViewTransitionTypeSet': Illegal constructor"); }
      get size() { return _moves.get(this).types.size; }
      has(v) { return _moves.get(this).types.has(`${v}`); }
      add(v) { const m = _moves.get(this); m.types.add(`${v}`); _moveTypes(m); return this; }
      delete(v) { const m = _moves.get(this), had = m.types.delete(`${v}`); if (had) _moveTypes(m); return had; }
      clear() { const m = _moves.get(this); m.types.clear(); _moveTypes(m); }
      keys() { return _moves.get(this).types.keys(); }
      values() { return _moves.get(this).types.values(); }
      entries() { return _moves.get(this).types.entries(); }
      forEach(fn, self) { _moves.get(this).types.forEach((v) => fn.call(self, v, v, this)); }
    }
    Object.defineProperty(ViewTransitionTypeSet.prototype, Symbol.iterator, { value: ViewTransitionTypeSet.prototype.values, writable: true, enumerable: false, configurable: true });
    const _moveAt = (t) => { const m = _moves.get(t); if (!m || m.view !== t) throw new TypeError('Illegal invocation'); return m; };
    class ViewTransition {
      constructor(key) { if (key !== _moves) throw new TypeError("Failed to construct 'ViewTransition': Illegal constructor"); }
      get finished() { return _moveAt(this).finished.promise; }
      get ready() { return _moveAt(this).ready.promise; }
      get updateCallbackDone() { return _moveAt(this).updated.promise; }
      get types() { return _moveAt(this).list; }
      skipTransition() { const m = _moveAt(this); if (m.phase !== 'done') _moveSkip(m, _moveFault('AbortError', 'skipped')); }
    }
    for (const C of [ViewTransition, ViewTransitionTypeSet]) {
      for (const name of Object.getOwnPropertyNames(C.prototype)) if (name !== 'constructor') Object.defineProperty(C.prototype, name, { enumerable: true });
      Object.defineProperty(C.prototype, Symbol.toStringTag, { value: C.name, writable: false, enumerable: false, configurable: true });
      Object.defineProperty(G, C.name, { value: C, writable: true, enumerable: false, configurable: true });
    }

    // 7.10, and no type matches any more
    const _moveClear = (m) => {
      if (_moveOf.get(m.doc) !== m) return;
      _moveOf.delete(m.doc);
      _H.__brwsr_transition(_moveAsk.clear, m.doc);
      _H.__brwsr_transition_types(m.doc, null);
      _moveFrames();
    };
    // 7.5; "finished" follows the callback, which runs in any case
    const _moveSkip = (m, reason) => {
      if (!m.called) _moveLater(m, _moveCall);
      _moveClear(m);
      m.phase = 'done';
      m.ready.reject(reason);
      m.finished.resolve(m.updated.promise.then(() => undefined));
    };
    // 7.4
    const _moveCall = (m) => {
      if (m.called) return;
      m.called = true;
      if (m.phase !== 'done') m.phase = 'called';
      let given;
      try { given = m.update ? Reflect.apply(m.update, undefined, []) : undefined; } catch (e) { given = Promise.reject(e); }
      const late = _sys.setTimeout(() => { if (m.phase !== 'done') _moveSkip(m, _moveFault('TimeoutError', 'aborted because of timeout in DOM update')); }, _moveWaitMs);
      new Promise((resolve) => resolve(given)).then(() => {
        _sys.clearTimeout(late);
        if (m.phase !== 'done') _moveActivate(m);
        m.updated.resolve();
      }, (reason) => {
        _sys.clearTimeout(late);
        m.updated.reject(reason);
        if (m.phase === 'done') return;
        m.ready.promise.catch(() => {});
        _moveSkip(m, reason);
      });
    };
    // 7.3, its second part
    const _moveActivate = (m) => {
      if (_H.__brwsr_transition(_moveAsk.activate, m.doc) !== _moveGoes) return _moveSkip(m, _moveInvalid());
      m.updated.resolve();
      m.phase = 'moves';
      _moveFrames();
      m.ready.resolve();
    };
    // 7.2 "perform pending transition operations", in each frame
    _H.__brwsr_transition_step = () => {
      for (const m of [..._moveOf.values()]) {
        if (m.phase === 'capture') {
          if (_H.__brwsr_transition(_moveAsk.capture, m.doc) !== _moveGoes) { _moveSkip(m, _moveInvalid()); continue; }
          m.phase = 'captured';
          _moveLater(m, _moveCall);
        } else if (m.phase === 'moves') {
          const now = _H.__brwsr_transition(_moveAsk.step, m.doc);
          if (now === _moveDone) {
            m.phase = 'done';
            _moveClear(m);
            m.finished.resolve();
          } else if (now !== _moveGoes) _moveSkip(m, _moveInvalid());
        }
      }
      _moveFrames();
    };
    _H.__brwsr_transition_hidden = (d) => {
      const m = _moveOf.get(d);
      if (m) _moveSkip(m, _moveFault('InvalidStateError', 'skipped because document visibility state has become hidden.'));
    };
    const _moveArguments = (given) => {
      const fail = (why) => new TypeError("Failed to execute 'startViewTransition' on 'Document': " + why);
      if (given === undefined || given === null) return [null, []];
      if (typeof given === 'function') return [given, []];
      if (typeof given !== 'object') throw fail('Overload resolution failed.');
      const { types, update } = given;
      if (update !== undefined && update !== null && typeof update !== 'function') throw fail("Failed to read the 'update' property from 'StartViewTransitionOptions': The provided value is not a function.");
      if (types !== undefined && types !== null && typeof types[Symbol.iterator] !== 'function') throw fail("Failed to read the 'types' property from 'StartViewTransitionOptions': The provided value cannot be converted to a sequence.");
      return [update || null, Array.from(types || [], (v) => `${v}`)];
    };
    Object.defineProperty(Document.prototype, 'startViewTransition', { value: { startViewTransition() {
      if (!(this instanceof Document)) throw new TypeError('Illegal invocation');
      const [update, types] = _moveArguments(arguments[0]);
      const view = new ViewTransition(_moves), list = new ViewTransitionTypeSet(_moves);
      const m = { doc: this, view, list, types: new Set(types), update, phase: 'capture', called: false, updated: _movePromise(), ready: _movePromise(), finished: _movePromise() };
      _moves.set(view, m);
      _moves.set(list, m);
      if (this.visibilityState === 'hidden') {
        _moveSkip(m, _moveFault('InvalidStateError', 'skipped because document visibility state is hidden.'));
        return view;
      }
      const before = _moveOf.get(this);
      if (before) _moveSkip(before, _moveFault('AbortError', 'skipped'));
      _moveOf.set(this, m);
      _moveTypes(m);
      _moveFrames();
      return view;
    } }.startViewTransition, writable: true, enumerable: true, configurable: true });
)JS"
