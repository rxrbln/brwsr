// WritableStream, TransformStream, queuing strategies and pipes of the Streams Standard, and the transform streams
// of the Encoding and the Compression Standard
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
// Part of kLazyStreams in js_engine.cc; ReadableStream, its helpers and G, _H are defined there

R"JS(
  const _need = (n, has, what) => { if (has < n) throw new TypeError(what + ': ' + n + ' argument' + (n > 1 ? 's' : '') + ' required, but only ' + has + ' present.'); };
  const _bufferSource = _H.__brwsr_buffer_source, _Decoder = G.TextDecoder;

  // The one size function of a strategy is the same for all its objects
  const _sizeOfBytes = { size(chunk) { return chunk.byteLength; } }.size, _sizeOfOne = { size() { return 1; } }.size;
  const _mark = (name, given, init) => {
    _need(1, given, "Failed to construct '" + name + "'");
    const mark = init === undefined || init === null ? undefined : init.highWaterMark;
    if (mark === undefined) throw new TypeError("Failed to construct '" + name + "': Failed to read the 'highWaterMark' property from 'QueuingStrategyInit': Required member is undefined.");
    return Number(mark);
  };
  class ByteLengthQueuingStrategy {
    constructor(init) { this._highWaterMark = _mark('ByteLengthQueuingStrategy', arguments.length, init); }
    get size() { return _sizeOfBytes; }
  }
  class CountQueuingStrategy {
    constructor(init) { this._highWaterMark = _mark('CountQueuingStrategy', arguments.length, init); }
    get size() { return _sizeOfOne; }
  }
  for (const C of [ByteLengthQueuingStrategy, CountQueuingStrategy]) _members(C, 'highWaterMark');

  // A promise that somebody else settles, and whether that is still to come
  const _wait = () => {
    const d = { pending: true };
    d.promise = new Promise((resolve, reject) => {
      d.resolve = (v) => { d.pending = false; resolve(v); };
      d.reject = (e) => { d.pending = false; reject(e); };
    });
    d.promise.catch(() => {});
    return d;
  };
  const _done = (v) => { const d = _wait(); d.resolve(v); return d; };
  const _failed = (e) => { const d = _wait(); d.reject(e); return d; };
  // Callbacks of a page's object, which are looked at once
  const _methods = (what, name, o, names) => names.map((n) => {
    const f = o[n];
    if (f !== undefined && typeof f !== 'function') throw new TypeError(what + name + '.' + n + ' must be a function or undefined');
    return f;
  });
  const _object = (what, o) => { if (o === null) throw new TypeError(what + 'Cannot convert undefined or null to object'); return Object(o); };
  const _strategy = (what, strategy, usual) => {
    const given = strategy === undefined || strategy === null ? {} : strategy, size = given.size, mark = given.highWaterMark;
    if (size !== undefined && typeof size !== 'function') throw new TypeError(what + "A queuing strategy's size property must be a function");
    const n = mark === undefined ? usual : Number(mark);
    if (!(n >= 0)) throw new RangeError(what + "A queuing strategy's highWaterMark property must be a nonnegative, non-NaN number");
    return [n, size];
  };

  // --- WritableStream ---

  class WritableStreamDefaultController {
    constructor(key, stream, hwm, size, sink) {
      if (key !== _internal) throw new TypeError("Failed to construct 'WritableStreamDefaultController': Illegal constructor");
      this._stream = stream; this._hwm = hwm; this._size = size; this._sink = sink;
      this._queue = []; this._total = 0; this._started = false; this._abort = new G.AbortController();
      stream._controller = this;
    }
    get signal() { return this._abort.signal; }
    error(e) { if (this._stream._state === 'writable') _failSink(this, e); }
  }
  const _room = (c) => c._hwm - c._total;
  const _closeMark = {}; // in the queue
  function _startSink(c, started) {
    const s = c._stream;
    _pressure(s, _room(c) <= 0);
    Promise.resolve(started).then(() => { c._started = true; _advance(c); }, (e) => { c._started = true; _reject(s, e); });
  }
  const _forgetSink = (c) => { c._sink = {}; c._size = undefined; };
  function _failSink(c, e) { _forgetSink(c); _startErroring(c._stream, e); }
  function _advance(c) {
    const s = c._stream;
    if (!c._started || s._inWrite) return;
    if (s._state === 'erroring') { _finishErroring(s); return; }
    if (!c._queue.length) return;
    const head = c._queue[0];
    if (head.value === _closeMark) {
      s._inClose = s._closing; s._closing = null;
      c._queue.shift(); c._total = 0;
      const closed = c._sink.close ? c._sink.close() : Promise.resolve();
      _forgetSink(c);
      closed.then(() => {
        s._inClose.resolve(undefined); s._inClose = null;
        if (s._state === 'erroring') {
          s._storedError = undefined;
          if (s._pendingAbort) { s._pendingAbort.wait.resolve(undefined); s._pendingAbort = null; }
        }
        s._state = 'closed';
        if (s._writer) s._writer._closed.resolve(undefined);
      }, (e) => {
        s._inClose.reject(e); s._inClose = null;
        if (s._pendingAbort) { s._pendingAbort.wait.reject(e); s._pendingAbort = null; }
        _reject(s, e);
      });
      return;
    }
    s._inWrite = s._writes.shift();
    (c._sink.write ? c._sink.write(head.value, c) : Promise.resolve()).then(() => {
      s._inWrite.resolve(undefined); s._inWrite = null;
      c._queue.shift();
      c._total = c._queue.length ? Math.max(0, c._total - head.size) : 0;
      if (!_closesSoon(s) && s._state === 'writable') _pressure(s, _room(c) <= 0);
      _advance(c);
    }, (e) => {
      if (s._state === 'writable') _forgetSink(c);
      s._inWrite.reject(e); s._inWrite = null;
      _reject(s, e);
    });
  }

  const _closesSoon = (s) => s._closing !== null || s._inClose !== null;
  function _pressure(s, on) {
    const w = s._writer;
    if (w && on !== s._pressed) {
      if (on) w._ready = _wait();
      else w._ready.resolve(undefined);
    }
    s._pressed = on;
  }
  function _reject(s, e) { if (s._state === 'writable') _startErroring(s, e); else _finishErroring(s); }
  const _rejected = (d, e) => { if (!d.pending) return _failed(e); d.reject(e); return d; };
  function _startErroring(s, e) {
    s._state = 'erroring';
    s._storedError = e;
    if (s._writer) s._writer._ready = _rejected(s._writer._ready, e);
    if (!s._inWrite && !s._inClose && s._controller._started) _finishErroring(s);
  }
  function _finishErroring(s) {
    const c = s._controller, e = s._storedError;
    s._state = 'errored';
    c._queue = []; c._total = 0;
    for (const w of s._writes.splice(0)) w.reject(e);
    const abort = s._pendingAbort;
    s._pendingAbort = null;
    if (!abort) { _rejectClosed(s); return; }
    if (abort.erroring) { abort.wait.reject(e); _rejectClosed(s); return; }
    const aborted = s._onAbort ? s._onAbort(abort.reason) : Promise.resolve();
    _forgetSink(c);
    aborted.then(() => { abort.wait.resolve(undefined); _rejectClosed(s); }, (x) => { abort.wait.reject(x); _rejectClosed(s); });
  }
  function _rejectClosed(s) {
    s._onAbort = null;
    if (s._closing) { s._closing.reject(s._storedError); s._closing = null; }
    if (s._writer) s._writer._closed.reject(s._storedError);
  }
  function _abortStream(s, reason) {
    if (s._state === 'closed' || s._state === 'errored') return Promise.resolve();
    s._controller._abort.abort(reason);
    if (s._state === 'closed' || s._state === 'errored') return Promise.resolve();
    if (s._pendingAbort) return s._pendingAbort.wait.promise;
    const erroring = s._state === 'erroring', wait = _wait();
    s._pendingAbort = { wait, reason: erroring ? undefined : reason, erroring };
    if (!erroring) _startErroring(s, reason);
    return wait.promise;
  }
  function _closeSink(s) {
    if (s._state === 'closed' || s._state === 'errored') return Promise.reject(new TypeError('Cannot close a ' + s._state.toUpperCase() + ' writable stream'));
    const wait = s._closing = _wait(), c = s._controller;
    if (s._writer && s._pressed && s._state === 'writable') s._writer._ready.resolve(undefined);
    c._queue.push({ value: _closeMark, size: 0 });
    _advance(c);
    return wait.promise;
  }
  function _writeTo(w, chunk) {
    const s = w._stream, c = s._controller;
    let size = 1;
    if (c._size) {
      try {
        size = Number((0, c._size)(chunk));
        if (!(size >= 0) || size === Infinity) throw new RangeError("The return value of a queuing strategy's size function must be a finite, non-NaN, non-negative number");
      } catch (e) { if (s._state === 'writable') _failSink(c, e); size = 1; }
    }
    if (s !== w._stream) return Promise.reject(_writerGone('be written to'));
    if (s._state === 'errored') return Promise.reject(s._storedError);
    if (_closesSoon(s)) return Promise.reject(new TypeError('Cannot write to a closing writable stream'));
    if (s._state === 'closed') return Promise.reject(new TypeError('Cannot write to a CLOSED writable stream'));
    if (s._state === 'erroring') return Promise.reject(s._storedError);
    const wait = _wait();
    s._writes.push(wait);
    c._queue.push({ value: chunk, size });
    c._total += size;
    _pressure(s, _room(c) <= 0);
    _advance(c);
    return wait.promise;
  }
  const _writerGone = (what) => new TypeError('This writable stream writer has been released and cannot ' + what);
  const _goneFor = (name, what) => new TypeError("Failed to execute '" + name + "' on 'WritableStreamDefaultWriter': " + _writerGone(what).message);

  class WritableStream {
    constructor(sink, strategy) {
      const what = "Failed to construct 'WritableStream': ", o = sink === undefined ? {} : _object(what, sink);
      const [hwm, size] = _strategy(what, strategy, 1);
      if (o.type !== undefined) throw new RangeError(what + 'Invalid type is specified');
      const [start, write, close, abort] = _methods(what, 'underlyingSink', o, ['start', 'write', 'close', 'abort']);
      _makeWritable(this, hwm, size, (c) => start ? start.call(o, c) : undefined, {
        write: write && ((chunk, c) => _callWith(write, o, [chunk, c])), close: close && (() => _callWith(close, o, [])) }, abort && ((reason) => _callWith(abort, o, [reason])));
    }
    get locked() { return this._writer !== null; }
    abort(reason) {
      if (this._writer) return Promise.reject(new TypeError("Failed to execute 'abort' on 'WritableStream': Cannot abort a locked stream"));
      return _abortStream(this, reason);
    }
    close() {
      const what = "Failed to execute 'close' on 'WritableStream': ";
      if (this._writer) return Promise.reject(new TypeError(what + 'Cannot close a locked stream'));
      if (_closesSoon(this)) return Promise.reject(new TypeError(what + 'Cannot close a writable stream that has already been requested to be closed'));
      return _closeSink(this);
    }
    getWriter() {
      if (this._writer) throw new TypeError("Failed to execute 'getWriter' on 'WritableStream': Cannot create writer when WritableStream is locked");
      return new WritableStreamDefaultWriter(this);
    }
  }
  const _callWith = (f, self, given) => { try { return Promise.resolve(f.apply(self, given)); } catch (e) { return Promise.reject(e); } };
  function _makeWritable(s, hwm, size, start, sink, abort) {
    s._state = 'writable'; // 'erroring' until the sink is through, then 'errored'; or 'closed'
    s._storedError = undefined; s._writer = null; s._pressed = false;
    s._writes = []; s._inWrite = s._closing = s._inClose = s._pendingAbort = null;
    s._onAbort = abort;
    const c = new WritableStreamDefaultController(_internal, s, hwm, size, sink);
    _startSink(c, start(c));
    return s;
  }

  class WritableStreamDefaultWriter {
    constructor(stream) {
      const what = "Failed to construct 'WritableStreamDefaultWriter'";
      _need(1, arguments.length, what);
      if (!(stream instanceof WritableStream)) throw new TypeError(what + ": parameter 1 is not of type 'WritableStream'.");
      if (stream._writer) throw new TypeError(what + ': Cannot create writer when WritableStream is locked');
      this._stream = stream;
      stream._writer = this;
      const state = stream._state, e = stream._storedError;
      this._ready = state === 'erroring' || state === 'errored' ? _failed(e) : state === 'writable' && !_closesSoon(stream) && stream._pressed ? _wait() : _done();
      this._closed = state === 'errored' ? _failed(e) : state === 'closed' ? _done() : _wait();
    }
    get closed() { return this._closed.promise; }
    get desiredSize() {
      const s = this._stream;
      if (!s) throw new TypeError("Failed to read the 'desiredSize' property from 'WritableStreamDefaultWriter': " + _writerGone('be used to get the desiredSize').message);
      return s._state === 'errored' || s._state === 'erroring' ? null : s._state === 'closed' ? 0 : _room(s._controller);
    }
    get ready() { return this._ready.promise; }
    abort(reason) { return this._stream ? _abortStream(this._stream, reason) : Promise.reject(_goneFor('abort', 'be aborted')); }
    close() {
      const s = this._stream;
      if (!s) return Promise.reject(_goneFor('close', 'be closed'));
      if (_closesSoon(s)) return Promise.reject(new TypeError("Failed to execute 'close' on 'WritableStreamDefaultWriter': Cannot close a writable stream that has already been requested to be closed"));
      return _closeSink(s);
    }
    releaseLock() {
      const s = this._stream;
      if (!s) return;
      const e = _writerGone("be used to monitor the stream's state");
      this._ready = _rejected(this._ready, e);
      this._closed = _rejected(this._closed, e);
      s._writer = null;
      this._stream = undefined;
    }
    write(chunk) { return this._stream ? _writeTo(this, chunk) : Promise.reject(_goneFor('write', 'be written to')); }
  }

  // --- TransformStream ---

  const _readable = (c) => c._stream._readable._controller;
  class TransformStreamDefaultController {
    constructor(key, stream) {
      if (key !== _internal) throw new TypeError("Failed to construct 'TransformStreamDefaultController': Illegal constructor");
      this._stream = stream;
      this._finish = null; // once the transform is flushed or cancelled
      stream._controller = this;
    }
    get desiredSize() { return _desired(_readable(this)); }
    enqueue(chunk) {
      const r = _readable(this), t = this._stream;
      if (!r._open()) throw new TypeError("Failed to execute 'enqueue' on 'TransformStreamDefaultController': Cannot enqueue a chunk into " + (r._stream._state === 'errored' ? 'an errored' : 'a closed') + ' readable stream');
      try { r._enqueue(chunk); } catch (e) {
        _failWritable(t, e);
        throw r._stream._storedError;
      }
      if (_full(r) !== t._pressed) _setPressure(t, true);
    }
    error(reason) { _failTransform(this._stream, reason); }
    terminate() {
      const r = _readable(this);
      if (r._open()) r._close();
      _failWritable(this._stream, new TypeError('The transform stream has been terminated'));
    }
  }
  const _full = (r) => !(r._stream._reader && r._stream._reader._reads && r._stream._reader._reads.length) && !(_desired(r) > 0);
  function _setPressure(t, on) {
    if (t._change) t._change.resolve(undefined);
    t._change = _wait();
    t._pressed = on;
  }
  function _failTransform(t, e) { _error(t._readable._controller, e); _failWritable(t, e); }
  function _failWritable(t, e) {
    const c = t._controller;
    c._transform = c._flush = c._cancel = undefined;
    if (t._writable._state === 'writable') _failSink(t._writable._controller, e);
    if (t._pressed) _setPressure(t, false);
  }
  const _transformed = (t, chunk) => (t._controller._transform ? t._controller._transform(chunk) : Promise.resolve()).catch((e) => { _failTransform(t, e); throw e; });
  // The end from either side: run is flush or cancel, then the other side gets its end
  function _endTransform(t, run, then, fail) {
    const c = t._controller;
    if (c._finish) return c._finish.promise;
    c._finish = _wait();
    const ran = run ? run() : Promise.resolve();
    c._transform = c._flush = c._cancel = undefined;
    ran.then(() => { then(c._finish); }, (e) => { fail(e); c._finish.reject(e); });
    return c._finish.promise;
  }
  class TransformStream {
    constructor(transformer, writableStrategy, readableStrategy) {
      const what = "Failed to construct 'TransformStream': ", o = transformer === undefined ? {} : _object(what, transformer);
      const wanted = _strategy(what, writableStrategy, 1), kept = _strategy(what, readableStrategy, 0);
      if (o.readableType !== undefined) throw new RangeError(what + 'Invalid readableType was specified');
      if (o.writableType !== undefined) throw new RangeError(what + 'Invalid writableType was specified');
      const [start, transform, flush, cancel] = _methods(what, 'transformer', o, ['start', 'transform', 'flush', 'cancel']);
      _makeTransform(this, {
        start: start && ((c) => start.call(o, c)),
        transform: transform ? (chunk, c) => _callWith(transform, o, [chunk, c]) : (chunk, c) => _callWith(c.enqueue, c, [chunk]),
        flush: flush && ((c) => _callWith(flush, o, [c])), cancel: cancel && ((reason) => _callWith(cancel, o, [reason]))
      }, wanted, kept);
    }
  }
  _members(TransformStream, 'readable writable');
  function _makeTransform(t, how, [hwm, size], [kept, sizeOut]) {
    const started = _wait();
    t._pressed = undefined; t._change = null;
    const sink = {
      write(chunk) {
        if (!t._pressed) return _transformed(t, chunk);
        return t._change.promise.then(() => {
          if (t._writable._state === 'erroring') throw t._writable._storedError;
          return _transformed(t, chunk);
        });
      },
      close() {
        const r = t._readable;
        return _endTransform(t, t._controller._flush, (end) => {
          if (r._state === 'errored') end.reject(r._storedError);
          else { if (r._controller._open()) r._controller._close(); end.resolve(undefined); }
        }, (e) => _error(r._controller, e));
      }
    };
    t._writable = _makeWritable(Object.create(WritableStream.prototype), hwm, size, () => started.promise, sink, (reason) => {
      const r = t._readable;
      return _endTransform(t, t._controller._cancel && (() => t._controller._cancel(reason)), (end) => {
        if (r._state === 'errored') end.reject(r._storedError);
        else { _error(r._controller, reason); end.resolve(undefined); }
      }, (e) => _error(r._controller, e));
    });
    t._readable = new ReadableStream({
      start() { return started.promise; },
      pull() { _setPressure(t, false); return t._change.promise; },
      cancel(reason) {
        const w = t._writable;
        return _endTransform(t, t._controller._cancel && (() => t._controller._cancel(reason)), (end) => {
          if (w._state === 'errored') end.reject(w._storedError);
          else {
            if (w._state === 'writable') _failSink(w._controller, reason);
            if (t._pressed) _setPressure(t, false);
            end.resolve(undefined);
          }
        }, (e) => {
          if (w._state === 'writable') _failSink(w._controller, e);
          if (t._pressed) _setPressure(t, false);
        });
      }
    }, { highWaterMark: kept, size: sizeOut });
    _setPressure(t, true);
    const c = new TransformStreamDefaultController(_internal, t);
    c._transform = how.transform && ((chunk) => how.transform(chunk, c));
    c._flush = how.flush && (() => how.flush(c));
    c._cancel = how.cancel;
    started.resolve(how.start ? how.start(c) : undefined);
    return t;
  }
  for (const C of [WritableStream, WritableStreamDefaultWriter, WritableStreamDefaultController, TransformStream, TransformStreamDefaultController])
    Object.defineProperty(C, 'length', { value: C === WritableStreamDefaultWriter ? 1 : 0, configurable: true });

  // --- Pipes: reads only as far as the destination has room, and waits for no single write ---

  function _pipe(source, dest, { preventClose, preventAbort, preventCancel, signal }) {
    const reader = new ReadableStreamDefaultReader(source), writer = new WritableStreamDefaultWriter(dest), end = _wait();
    source._disturbed = true;
    let ending = false, lastWrite = Promise.resolve(), stop = null;
    const finish = (failed, e) => {
      writer.releaseLock();
      reader.releaseLock();
      if (stop) signal.removeEventListener('abort', stop);
      if (failed) end.reject(e); else end.resolve(undefined);
    };
    // Writes that were started end first, also those that come in between
    const written = () => { const last = lastWrite; return last.then(() => last === lastWrite ? undefined : written()); };
    const shutDown = (action, failed, e) => {
      if (ending) return;
      ending = true;
      const go = () => { if (action) action().then(() => finish(failed, e), (x) => finish(true, x)); else finish(failed, e); };
      if (dest._state === 'writable' && !_closesSoon(dest)) written().then(go); else go();
    };
    const sourceFailed = () => shutDown(preventAbort ? null : () => _abortStream(dest, source._storedError), true, source._storedError);
    const destFailed = () => shutDown(preventCancel ? null : () => _cancelStream(source, dest._storedError), true, dest._storedError);
    const sourceClosed = () => shutDown(preventClose ? null : () => {
      if (_closesSoon(dest) || dest._state === 'closed') return Promise.resolve();
      return dest._state === 'errored' ? Promise.reject(dest._storedError) : _closeSink(dest);
    }, false);
    if (signal) {
      stop = () => {
        const e = signal.reason;
        shutDown(() => {
          const actions = [];
          if (!preventAbort) actions.push(() => dest._state === 'writable' ? _abortStream(dest, e) : Promise.resolve());
          if (!preventCancel) actions.push(() => source._state === 'readable' ? _cancelStream(source, e) : Promise.resolve());
          return Promise.all(actions.map((a) => a()));
        }, true, e);
      };
      if (signal.aborted) { stop(); return end.promise; }
      signal.addEventListener('abort', stop, { once: true });
    }
    if (source._state === 'errored') sourceFailed(); else reader._closed.promise.catch(sourceFailed);
    if (dest._state === 'errored' || dest._state === 'erroring') destFailed(); else writer._closed.promise.catch(destFailed);
    if (source._state === 'closed') sourceClosed(); else reader._closed.promise.then(sourceClosed, () => {});
    if (_closesSoon(dest) || dest._state === 'closed') {
      const e = new TypeError('Destination stream closed');
      shutDown(preventCancel ? null : () => _cancelStream(source, e), true, e);
    }
    const read = {
      resolve({ value, done }) {
        if (done) return;
        lastWrite = _writeTo(writer, value).then(() => {}, () => {});
        step();
      },
      reject() {}
    };
    function step() {
      if (ending) return;
      writer._ready.promise.then(() => { if (!ending && source._state === 'readable') source._controller._read(read); }, () => {});
    }
    step();
    return end.promise;
  }
  const _pipeOptions = (what, options) => {
    const o = options === undefined || options === null ? {} : options, signal = o.signal;
    const given = { preventAbort: !!o.preventAbort, preventCancel: !!o.preventCancel, preventClose: !!o.preventClose, signal };
    if (signal !== undefined && !(signal instanceof G.AbortSignal)) throw new TypeError(what + "Failed to read the 'signal' property from 'StreamPipeOptions': Failed to convert value to 'AbortSignal'.");
    return given;
  };
  // Methods of ReadableStream
  Object.defineProperties(ReadableStream.prototype, Object.getOwnPropertyDescriptors({
    pipeTo(destination, options) {
      const what = "Failed to execute 'pipeTo' on 'ReadableStream'";
      try {
        _need(1, arguments.length, what);
        if (!(destination instanceof WritableStream)) throw new TypeError(what + ": parameter 1 is not of type 'WritableStream'.");
        const how = _pipeOptions(what + ': ', options);
        if (this._reader) throw new TypeError(what + ': Cannot pipe a locked stream');
        if (destination._writer) throw new TypeError(what + ': Cannot pipe to a locked stream');
        return _pipe(this, destination, how);
      } catch (e) { return Promise.reject(e); }
    },
    pipeThrough(transform, options) {
      const what = "Failed to execute 'pipeThrough' on 'ReadableStream'", pair = {};
      _need(1, arguments.length, what);
      for (const [name, C] of [['readable', ReadableStream], ['writable', WritableStream]]) {
        const s = pair[name] = transform === undefined || transform === null ? undefined : transform[name], read = what + ": Failed to read the '" + name + "' property from 'ReadableWritablePair': ";
        if (s === undefined) throw new TypeError(read + 'Required member is undefined.');
        if (!(s instanceof C)) throw new TypeError(read + "Failed to convert value to '" + C.name + "'.");
      }
      const how = _pipeOptions(what + ': ', options);
      if (this._reader) throw new TypeError(what + ': Cannot pipe a locked stream');
      if (pair.writable._writer) throw new TypeError(what + ": parameter 1's 'writable' is locked");
      _pipe(this, pair.writable, how);
      return pair.readable;
    }
  }));

  // --- Transform streams of the browser ---

  // An interface with a readable and a writable side, which a transform inside of it has
  const _with = (o, how) => {
    const t = _makeTransform(Object.create(TransformStream.prototype), how, [1, undefined], [0, undefined]);
    o._readable = t._readable;
    o._writable = t._writable;
  };
  const _do = (f) => (...given) => _callWith(f, undefined, given);
  class TextEncoderStream {
    constructor() {
      let half = ''; // the first half of a surrogate pair whose other one comes with the next chunk
      _with(this, {
        transform: _do((chunk, c) => {
          let s = half + String(typeof chunk === 'symbol' ? chunk + '' : chunk);
          const last = s.length ? s.charCodeAt(s.length - 1) : 0;
          half = last >= 0xD800 && last < 0xDC00 ? s.slice(-1) : '';
          if (half) s = s.slice(0, -1);
          if (s) c.enqueue(_utf8ToBytes(s));
        }),
        flush: _do((c) => { if (half) c.enqueue(new Uint8Array([0xEF, 0xBF, 0xBD])); })
      });
    }
    get encoding() { return 'utf-8'; }
  }
  _members(TextEncoderStream, 'readable writable');
  class TextDecoderStream {
    constructor(label, options) {
      let dec;
      try { dec = new _Decoder(label, options); } catch (e) { throw e instanceof RangeError ? new RangeError(e.message.replace("'TextDecoder'", "'TextDecoderStream'")) : e; }
      this._encoding = dec.encoding; this._fatal = dec.fatal; this._ignoreBOM = dec.ignoreBOM;
      const text = (c, ...given) => {
        let s;
        try { s = dec.decode(...given); } catch (e) { throw new TypeError(e.message.replace(/^Failed to execute 'decode' on 'TextDecoder': /, '')); }
        if (s) c.enqueue(s);
      };
      _with(this, { transform: _do((chunk, c) => text(c, _bufferArgument(chunk, '', 1, undefined, 2), { stream: true })), flush: _do((c) => text(c)) });
    }
  }
  Object.defineProperty(TextDecoderStream, 'length', { value: 0, configurable: true });
  _members(TextDecoderStream, 'encoding fatal ignoreBOM readable writable');

  const _formats = ['deflate-raw', 'deflate', 'gzip'];
  const _codecGone = new FinalizationRegistry((id) => _H.__brwsr_codec_end(id)); // of streams that nobody reads to their end
  const _codecErrors = [, 'The compressed data was not valid.', 'Junk found after end of compressed data.', 'Compressed input was truncated.'];
  function _codec(o, packs, format) {
    const name = packs ? 'CompressionStream' : 'DecompressionStream', s = String(format), n = _formats.indexOf(s);
    if (n < 0) throw new TypeError("Failed to construct '" + name + "': Unsupported compression format: '" + s + "'");
    const id = _H.__brwsr_codec_start(packs, n), key = {};
    const end = () => { _codecGone.unregister(key); _H.__brwsr_codec_end(id); };
    const run = (c, bytes, last) => {
      const parts = [], error = _H.__brwsr_codec_run(id, bytes, last, parts);
      if (last || error) end();
      for (const part of parts) c.enqueue(new Uint8Array(part));
      if (error) throw new TypeError(_codecErrors[error]);
    };
    _with(o, {
      transform: _do((chunk, c) => {
        const bytes = _bufferSource(chunk, 0, '');
        if (!bytes) throw new TypeError("The provided value is not of type '(ArrayBuffer or ArrayBufferView)'.");
        run(c, bytes, false);
      }),
      flush: _do((c) => run(c, undefined, true)), cancel: _do(end)
    });
    _codecGone.register(o._readable._controller, id, key);
  }
  class CompressionStream {
    constructor(format) { _need(1, arguments.length, "Failed to construct 'CompressionStream'"); _codec(this, true, format); }
  }
  class DecompressionStream {
    constructor(format) { _need(1, arguments.length, "Failed to construct 'DecompressionStream'"); _codec(this, false, format); }
  }
  for (const C of [CompressionStream, DecompressionStream]) _members(C, 'readable writable');
)JS"
