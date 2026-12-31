// The prelude's half of worker_scope.h: Worker for pages, and the global object of a dedicated Worker
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
// Part of kWebApiPrelude in js_engine.cc

R"JS(
  // --- Dedicated Workers (HTML 10.2) ---
  // on<type> as an attribute of an interface: a listener that is called where the first handler was set
  const _own = (name, type, init) => new G[name](type, init);
  function _handlerAttributes(proto, types) {
    for (const type of types) {
      const handlers = new WeakMap(), key = 'on' + type;
      Object.defineProperty(proto, key, {
        get() { const h = handlers.get(this); return h ? h.fn : null; },
        set(fn) {
          let h = handlers.get(this);
          if (!h) {
            handlers.set(this, h = { fn: null });
            this.addEventListener(type, (e) => { if (h.fn && h.fn.call(this, e) === false) e.preventDefault(); });
          }
          h.fn = typeof fn === 'function' ? fn : null;
        },
        enumerable: true, configurable: true
      });
    }
  }
  // Both ends of the port send [value] or, for an error, [message, address, line, column]
  const _workerPorts = new WeakMap();
  const _workerFail = "Failed to construct 'Worker': ";
  // The dictionary WorkerOptions as Web IDL converts it: its members by their names, before anything looks at the address
  function _workerOptions(o) {
    if (o === undefined || o === null) o = {};
    else if (typeof o !== 'object' && typeof o !== 'function') throw new TypeError(_workerFail + "The provided value is not of type 'WorkerOptions'.");
    const read = (key, type, ...values) => {
      const v = o[key];
      if (v === undefined) return values[0];
      const s = `${v}`;
      if (type && !values.includes(s)) throw new TypeError(_workerFail + "Failed to read the '" + key + "' property from 'WorkerOptions': The provided value '" + s + "' is not a valid enum value of type " + type + '.');
      return s;
    };
    return { credentials: read('credentials', 'RequestCredentials', 'same-origin', 'include', 'omit'), name: read('name', '', ''), type: read('type', 'WorkerType', 'classic', 'module') };
  }
  class Worker extends G.EventTarget {
    constructor(url, options) {
      if (!arguments.length) throw new TypeError(_workerFail + '1 argument required, but only 0 present.');
      super();
      url = `${url}`;
      const o = _workerOptions(options);
      let address;
      try { address = new G.URL(url, _H.__brwsr_worker_port ? _loc.href : G.document.baseURI || _loc.href).href; }
      catch (_) { throw new G.DOMException(_workerFail + "'" + url + "' is not a valid URL.", 'SyntaxError'); }
      const id = _H.__brwsr_worker_start(address, o.type === 'module', o.name);
      if (!id) {
        _sys.setTimeout(() => this.dispatchEvent(_own('Event', 'error', { cancelable: true })), 0);
        return;
      }
      const port = _importPort(id);
      _workerPorts.set(this, { id, port });
      port.onmessage = (e) => {
        const d = e.data;
        if (d.length === 1) { this.dispatchEvent(_own('MessageEvent', 'message', { data: d[0], ports: e.ports })); return; }
        const error = _own('ErrorEvent', 'error', { message: d[0], filename: d[1], lineno: d[2], colno: d[3], cancelable: true });
        if (this.dispatchEvent(error)) console.error(d[0] + ' (' + d[1] + ')');
      };
      port.onmessageerror = () => this.dispatchEvent(_own('MessageEvent', 'messageerror'));
    }
    postMessage(message, transfer) {
      const w = _workerPorts.get(this);
      if (w) w.port.postMessage([message], transfer);
      else _cloneMessage(message, transfer && transfer[Symbol.iterator] === undefined ? transfer.transfer : transfer);
    }
    terminate() {
      const w = _workerPorts.get(this);
      if (!w) return;
      _workerPorts.delete(this);
      w.port.onmessage = null;
      _H.__brwsr_worker_end(w.id);
      w.port.close();
    }
  }
  _handlerAttributes(Worker.prototype, ['message', 'messageerror', 'error']);
  G.Worker = Worker;

  const _workerNames = !_H.__brwsr_worker_port ? null : new Set((
    'Object Function Array Number parseFloat parseInt Infinity NaN undefined Boolean String Symbol Date Promise RegExp Error AggregateError EvalError RangeError ReferenceError ' +
    'SuppressedError SyntaxError TypeError URIError globalThis JSON Math Intl ArrayBuffer Atomics SharedArrayBuffer Uint8Array Int8Array Uint16Array Int16Array Uint32Array Int32Array ' +
    'Float16Array Float32Array Float64Array Uint8ClampedArray BigUint64Array BigInt64Array DataView Map BigInt Set Iterator WeakMap WeakSet WeakRef Proxy Reflect FinalizationRegistry ' +
    'DisposableStack AsyncDisposableStack decodeURI decodeURIComponent encodeURI encodeURIComponent escape unescape eval isFinite isNaN Temporal WebAssembly console ' +
    'AbortController AbortSignal Blob BroadcastChannel ByteLengthQueuingStrategy Cache CacheStorage CanvasGradient CanvasPattern CloseEvent CompressionStream CountQueuingStrategy Crypto ' +
    'CryptoKey CustomEvent DOMException DOMMatrix DOMMatrixReadOnly DOMPoint DOMPointReadOnly DOMQuad DOMRect DOMRectReadOnly DOMStringList DecompressionStream ErrorEvent Event EventSource ' +
    'EventTarget File FileList FileReader FontFace FormData Headers IDBCursor IDBCursorWithValue IDBDatabase IDBFactory IDBIndex IDBKeyRange IDBObjectStore IDBOpenDBRequest IDBRequest ' +
    'IDBTransaction IDBVersionChangeEvent ImageBitmap ImageData Lock LockManager MessageChannel MessageEvent MessagePort OffscreenCanvas OffscreenCanvasRenderingContext2D Path2D ' +
    'Performance PerformanceEntry PerformanceMark PerformanceMeasure PerformanceObserver PerformanceObserverEntryList PerformanceResourceTiming PermissionStatus Permissions ProgressEvent ' +
    'PromiseRejectionEvent ReadableByteStreamController ReadableStream ReadableStreamBYOBReader ReadableStreamBYOBRequest ReadableStreamDefaultController ReadableStreamDefaultReader ' +
    'Request Response StorageManager SubtleCrypto TextDecoder TextDecoderStream TextEncoder TextEncoderStream TextMetrics TransformStream TransformStreamDefaultController URL URLPattern ' +
    'URLSearchParams WebGL2RenderingContext WebGLActiveInfo WebGLBuffer WebGLContextEvent WebGLFramebuffer WebGLProgram WebGLQuery WebGLRenderbuffer WebGLRenderingContext WebGLSampler ' +
    'WebGLShader WebGLShaderPrecisionFormat WebGLSync WebGLTexture WebGLTransformFeedback WebGLUniformLocation WebGLVertexArrayObject WebSocket Worker WritableStream ' +
    'WritableStreamDefaultController WritableStreamDefaultWriter XMLHttpRequest XMLHttpRequestEventTarget XMLHttpRequestUpload atob btoa caches cancelAnimationFrame clearInterval ' +
    'clearTimeout createImageBitmap crossOriginIsolated crypto fetch indexedDB isSecureContext origin performance queueMicrotask reportError requestAnimationFrame setInterval setTimeout ' +
    'structuredClone addEventListener removeEventListener dispatchEvent').split(' '));
  // Only what the standards expose to Workers stays; parts that load later bring names of windows again, but not the `known` ones
  function _trimWorkerScope(known) {
    if (!_workerNames) return;
    for (const o of [G, Window.prototype])
      for (const name of Object.getOwnPropertyNames(o)) if (name !== 'constructor' && !name.startsWith('__rv_') && !_workerNames.has(name) && !(known && known.has(name))) delete o[name]; // exports need the engine's own
    for (const name of _workerNames) { // the ones loaded on first use
      const d = Object.getOwnPropertyDescriptor(Window.prototype, name);
      if (d && !Object.hasOwn(G, name)) Object.defineProperty(G, name, d);
    }
    // Interface objects do not show up in an enumeration (Web IDL 3.7)
    for (const name of Object.keys(G)) if (/^([A-Z]|__rv_)/.test(name)) Object.defineProperty(G, name, { enumerable: false });
  }
  function _enterWorkerScope() {
    const port = _importPort(_H.__brwsr_worker_port), module = _H.__brwsr_worker_module, base = new G.URL(_loc.href);
    const illegal = () => { throw new TypeError('Illegal constructor'); };
    class WorkerGlobalScope extends G.EventTarget { constructor() { illegal(); } }
    class DedicatedWorkerGlobalScope extends WorkerGlobalScope {}
    class WorkerLocation { constructor() { illegal(); } toString() { return this.href; } }
    class WorkerNavigator { constructor() { illegal(); } }
    const place = Object.create(WorkerLocation.prototype), old = G.navigator, navigator = Object.create(WorkerNavigator.prototype);
    for (const k of ['href', 'origin', 'protocol', 'host', 'hostname', 'port', 'pathname', 'search', 'hash'])
      Object.defineProperty(WorkerLocation.prototype, k, { get() { return base[k]; }, enumerable: true, configurable: true });
    for (const k of ['appCodeName', 'appName', 'appVersion', 'deviceMemory', 'hardwareConcurrency', 'language', 'languages', 'locks', 'onLine', 'permissions', 'platform', 'product', 'storage', 'userAgent', 'userAgentData'])
      if (k in old) Object.defineProperty(WorkerNavigator.prototype, k, { get() { return old[k]; }, enumerable: true, configurable: true });
    const importScripts = function importScripts(...urls) {
      if (module) throw new TypeError("Failed to execute 'importScripts' on 'WorkerGlobalScope': Module scripts don't support importScripts().");
      const list = urls.map((u) => {
        try { return new G.URL(String(u), base).href; }
        catch (_) { throw new G.DOMException("Failed to execute 'importScripts' on 'WorkerGlobalScope': The URL '" + u + "' is invalid.", 'SyntaxError'); }
      });
      for (const u of list) {
        const code = _H.__brwsr_worker_load(u);
        if (code === null) throw new G.DOMException("Failed to execute 'importScripts' on 'WorkerGlobalScope': The script at '" + u + "' failed to load.", 'NetworkError');
        _H.__brwsr_worker_run(code);
      }
    };
    const own = {
      self: G, location: place, navigator, name: _H.__brwsr_worker_name, importScripts, WorkerGlobalScope, DedicatedWorkerGlobalScope, WorkerLocation, WorkerNavigator,
      isSecureContext: G.isSecureContext || /^https:/.test(_originKey()), origin: /^null/.test(_originKey()) ? 'null' : _originKey(), crossOriginIsolated: false,
      postMessage(message, transfer) { port.postMessage([message], transfer); },
      close() { _H.__brwsr_worker_close(); }
    };
    for (const type of ['message', 'messageerror', 'error', 'languagechange', 'offline', 'online', 'rejectionhandled', 'unhandledrejection']) own['on' + type] = null;
    for (const name in own) _workerNames.add(name);
    _trimWorkerScope();
    for (const name in own) Object.defineProperty(G, name, { value: own[name], writable: true, enumerable: !/^[A-Z]/.test(name), configurable: true });
    for (const [o, c] of [[WorkerGlobalScope, 'WorkerGlobalScope'], [DedicatedWorkerGlobalScope, 'DedicatedWorkerGlobalScope'], [WorkerLocation, 'WorkerLocation'], [WorkerNavigator, 'WorkerNavigator']])
      Object.defineProperty(o.prototype, Symbol.toStringTag, { value: c, configurable: true });
    delete G[Symbol.toStringTag];
    Object.setPrototypeOf(G, DedicatedWorkerGlobalScope.prototype);
    // The messages wait for the end of the script
    _H.__brwsr_worker_ready = () => {
      port.onmessage = (e) => { G.dispatchEvent(_own('MessageEvent', 'message', { data: e.data[0], ports: e.ports })); };
      port.onmessageerror = () => { G.dispatchEvent(_own('MessageEvent', 'messageerror')); };
    };
    _H.__brwsr_worker_failed = (message, address, line, column) => { port.postMessage([message, address, line, column]); };
  }
)JS"
