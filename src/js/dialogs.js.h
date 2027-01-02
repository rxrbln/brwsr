// alert(), confirm(), prompt(), print() and the question before a document is left (HTML 7.4.2.4, 8.9)
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
// Part of kWebApiPrelude in js_engine.cc

R"JS(
  // Each window has them for itself; `id` is the number of its document, -1 that of the page
  const _dialogParts = (id) => {
    const ask = (kind, message, text) => _H.__brwsr_dialog(id, kind, message, text), given = (v) => v === undefined ? '' : `${v}`;
    const window = (o) => { if (o !== undefined && o !== null && o !== G && !o._brwsr_own) throw new TypeError('Illegal invocation'); };
    return {
      alert() { window(this); ask('alert', arguments.length ? `${arguments[0]}` : '', ''); },
      confirm() { window(this); return ask('confirm', given(arguments[0]), ''); },
      prompt() { window(this); return ask('prompt', given(arguments[0]), given(arguments[1])); },
      print() { window(this); _H.__brwsr_print(id); }
    };
  };
  Object.assign(G, _dialogParts(-1));
  const _enterDialogs = (own) => {
    if (own._hasDialogs) return;
    own._hasDialogs = true;
    const made = _dialogParts(_frameContext.get(own));
    for (const name of Object.keys(made)) if (!Object.hasOwn(own, name)) Object.defineProperty(own, name, { value: made[name], writable: true, enumerable: true, configurable: true });
  };
  // HTML 8.1.8.1: what a handler for beforeunload returns
  _H.__brwsr_unload_answer = (ev, answer) => {
    if (answer === undefined || answer === null) return;
    const text = `${answer}`;
    ev.preventDefault();
    if (ev.returnValue === '') ev.returnValue = text;
  };
  _H.__brwsr_before_unload = (iframe) => {
    const frame = iframe && _H.__brwsr_shown_state(iframe);
    if (iframe && !frame) return false;
    const ev = _own('BeforeUnloadEvent', 'beforeunload', { cancelable: true });
    if (frame) frame.win.dispatchEvent(ev); else _H.__brwsr_dispatch.call(G, ev);
    return ev.defaultPrevented || ev.returnValue !== '';
  };
)JS"
