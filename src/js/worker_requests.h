// Requests of dedicated Workers: their own script, importScripts() and fetch(). Part of js_engine.cc
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

// Runs in the Worker after its other globals exist
constexpr const char* kWorkerRequests = R"JS((function(G) {
  const _decodeBytes = G.__w_decode, _encodingName = G.__w_encoding;
  delete G.__w_decode; delete G.__w_encoding;
)JS"
#include "text_decoder.js.h"
R"JS(
  const start = G.__w_fetch_start, cancel = G.__w_fetch_cancel, load = G.__w_load, run = G.__w_run, answers = G.__w_answers;
  delete G.__w_fetch_start; delete G.__w_fetch_cancel; delete G.__w_load; delete G.__w_run; delete G.__w_answers;
  const href = G.location.href, waiting = new Map();
  const network = () => new TypeError('Failed to fetch');
  G.importScripts = function(...urls) {
    const list = urls.map((u) => {
      try { return new URL(String(u), href).href; } catch (_) { throw new DOMException("The URL '" + u + "' is invalid.", 'SyntaxError'); }
    });
    for (const u of list) {
      const code = load(u);
      if (code === null) throw new DOMException("The script at '" + u + "' failed to load.", 'NetworkError');
      run(code);
    }
  };
  const response = (r) => {
    const out = new G.Response(r.body, { status: r.status, statusText: r.statusText, url: r.url, headers: r.headers, _ab: r.bodyBuffer });
    const own = { type: r.type, url: r.url, redirected: r.redirected, status: r.status, statusText: r.statusText, ok: r.status >= 200 && r.status < 300, clone: () => response(r) };
    for (const k in own) Object.defineProperty(out, k, { value: own[k], configurable: true });
    return out;
  };
  const pairs = (h) => {
    const out = [];
    if (!h) return out;
    if (typeof h.forEach === 'function' && !Array.isArray(h)) h.forEach((v, k) => out.push([String(k), String(v)]));
    else for (const [k, v] of Array.isArray(h) ? h : Object.entries(h)) out.push([String(k), String(v)]);
    return out;
  };
  G.fetch = function(input, init) {
    return new Promise((resolve, reject) => {
      const from = input !== null && typeof input === 'object' && typeof input.url === 'string' ? input : {}, over = init || {};
      const pick = (k, d) => over[k] !== undefined ? over[k] : from[k] !== undefined ? from[k] : d;
      const u = new URL(from.url !== undefined ? from.url : String(input), href);
      if (u.username || u.password) throw new TypeError('The URL includes credentials: ' + u.href);
      let method = String(pick('method', 'GET')), body = pick('body', null);
      if (/^(delete|get|head|options|post|put)$/i.test(method)) method = method.toUpperCase();
      const headers = pairs(pick('headers', null)), signal = pick('signal', null);
      if (body !== null) {
        if (method === 'GET' || method === 'HEAD') throw new TypeError('Request with GET/HEAD method cannot have body.');
        let type = '';
        if (body instanceof ArrayBuffer) body = new Uint8Array(body);
        else if (ArrayBuffer.isView(body)) body = new Uint8Array(body.buffer, body.byteOffset, body.byteLength);
        else {
          type = body instanceof URLSearchParams ? 'application/x-www-form-urlencoded;charset=UTF-8' : 'text/plain;charset=UTF-8';
          body = String(body);
        }
        if (type && !headers.some(([k]) => k.toLowerCase() === 'content-type')) headers.push(['Content-Type', type]);
      }
      if (signal && signal.aborted) throw signal.reason;
      const options = { mode: String(pick('mode', 'cors')), credentials: String(pick('credentials', 'same-origin')),
                        redirect: String(pick('redirect', 'follow')), keepalive: !!pick('keepalive', false) };
      const handle = start(method, u.href, headers, body, options);
      if (!handle) throw network();
      waiting.set(handle, { resolve, reject });
      if (signal) signal.addEventListener('abort', () => {
        if (waiting.delete(handle)) { cancel(handle); reject(signal.reason); }
      });
    });
  };
  answers((handle, r) => {
    const w = waiting.get(handle);
    waiting.delete(handle);
    if (w) r ? w.resolve(response(r)) : w.reject(network());
  });
})(globalThis);
)JS";

[[gnu::noinline]] void call_timer_safe(JSRuntime& rt, JSVal fn, JSVal* args, u32 argc);
[[gnu::noinline]] void drain_microtasks_safe(JSRuntime& rt);
[[gnu::noinline]] JSVal make_http_response_safe(JSRuntime& rt, const JsHttpResponse& res);

DomBridge::WorkerState* worker_of(JSRuntime* wr) {
    const auto it = worker_rt_map().find(wr);
    return it != worker_rt_map().end() && it->second && it->second->owner && !it->second->owner->detached ? it->second : nullptr;
}

// Ends a Worker together with its requests
void drop_worker(DomBridge& br, uint32_t id) {
    std::erase_if(br.fetch_waiters, [&](const auto& kv) {
        if (kv.second.worker != id) return false;
        if (br.http_transport) br.http_transport->cancel(kv.first, kv.second.keepalive);
        return true;
    });
    const auto it = br.workers.find(id);
    if (it == br.workers.end()) return;
    if (it->second && it->second->rt) worker_rt_map().erase(it->second->rt.get());
    br.workers.erase(it);
}

// A request for which the scripts wait; the time on the network is not theirs
bool fetch_now(JSRuntime* r, DomBridge* br, const JsHttpRequest& req, JsHttpResponse& res) {
    if (!br->http_fetcher || !*br->http_fetcher) return false;
    const std::string key = req.destination + " " + fetch_fail_key(req);
    if (fetch_is_backed_off(br, key, req)) return false;
    const double start = vmNowMs();
    const bool ok = (*br->http_fetcher)(req, res);
    const double ms = vmNowMs() - start;
    if (r->execDeadlineMs > 0.0) r->execDeadlineMs += ms;
    if (r != br->rt && br->rt->execDeadlineMs > 0.0) br->rt->execDeadlineMs += ms;
    note_fetch_result(br, key, ok);
    return ok && res.status >= 200 && res.status < 300;
}

// HTML "run a worker": blob_text is what a blob: address stands for, all others are loaded
bool load_worker_script(JSRuntime* r, DomBridge* br, const std::string& url, const std::string* blob_text,
                        DomBridge::WorkerState& ws, std::string& code) {
    JsHttpRequest req;
    req.url = url;
    req.mode = "same-origin";
    req.destination = "worker";
    req.client_document = context_document_id(r, br);
    req.document = running_document_id(r, br);
    JsHttpResponse res;
    const bool alone = !br->http_fetcher || !*br->http_fetcher; // an engine without a browser has no policy
    if (!(alone && blob_text) && !fetch_now(r, br, req, res)) return false;
    ws.document = running_document_id(r, br);
    ws.context = isNum(r->alsContext) ? r->alsContext : JS_UNDEF;
    ws.client_document = req.client_document;
    ws.url = blob_text || res.final_url.empty() ? url : res.final_url;
    code = blob_text ? *blob_text : decode_text(res.body, Encoding::Utf8);
    const Url loaded = Url::parse(ws.url);
    ws.client.opaque_origin = loaded.scheme == "data";
    if (blob_text || (loaded.scheme != "http" && loaded.scheme != "https")) return true;
    ws.client.url = ws.url;
    ws.client.own_policy = true;
    for (const auto& [name, value] : res.headers) {
        if (ascii_ieq(name, "content-security-policy")) ws.client.csp = value;
        else if (ascii_ieq(name, "referrer-policy")) ws.client.referrer_policy = value;
    }
    return true;
}

// Also for scripts within scripts: what it throws is left in thrownVal
[[gnu::noinline]] bool run_worker_program(JSRuntime& wr, const std::string& code) {
    JSRuntime* volatile rt = &wr;
    ErrFrame ef;
    rt->pushErrFrame(ef);
    if (setjmp(ef.env) != 0) {
        rt->errTop = ef.prev;
        return false;
    }
    Parser parser(code, rt);
    Ast* prog = parser.parseProgram();
    Compiler comp(*rt);
    rt->runFunc(rt->newClosure(comp.compileProgram(prog, false)), rt->globalThisVal, nullptr, 0);
    rt->errTop = ef.prev;
    return true;
}

[[gnu::noinline]] void call_worker_safe(JSRuntime& wr, JSVal fn, const JSVal* args, u32 argc) {
    JSRuntime* volatile rt = &wr;
    const ScopedExecDeadline deadline(*rt, 2000.0);
    ErrFrame ef;
    rt->pushErrFrame(ef);
    if (setjmp(ef.env) == 0) {
        rt->call(fn, rt->globalThisVal, args, argc);
        rt->drainMicrotasks();
    }
    rt->errTop = ef.prev;
}

void install_worker_requests(JSRuntime* wrt) {
    const auto add = [&](const char* name, auto fn) { wrt->globals[wrt->internGlobal(name)] = make_native_fn(wrt, fn, name); };
    // (method, url, headers, body, options): a handle, 0 = refused
    add("__w_fetch_start", [](JSRuntime* wr, JSVal, const JSVal* a, u32 argc) -> JSVal {
        const auto* ws = worker_of(wr);
        if (!ws || argc < 5 || !ws->owner->http_transport || !ws->owner->http_transport->start) return fromNum(0);
        DomBridge* br = ws->owner;
        JsHttpRequest req = read_http_request(wr, br, a, argc);
        req.client_document = ws->client_document;
        req.document = ws->document;
        req.worker = &ws->client;
        FetchWaiter w{JS_UNDEF, ws->context, fetch_fail_key(req), vmNowMs(), req.keepalive, ws->id};
        if (fetch_is_backed_off(br, w.fail_key, req)) return fromNum(0);
        const uint64_t handle = br->http_transport->start(br->runtime_id, req);
        if (handle) br->fetch_waiters.emplace(handle, std::move(w));
        else note_fetch_result(br, w.fail_key, false);
        return fromNum(static_cast<double>(handle));
    });
    // What gets their answers; scripts of the Worker do not see it
    add("__w_answers", [](JSRuntime* wr, JSVal, const JSVal* a, u32 argc) -> JSVal {
        if (auto* ws = worker_of(wr); ws && argc > 0) ws->settle = a[0];
        return JS_UNDEF;
    });
    wrt->hostMarkRoots = [](JSRuntime* wr, void*) {
        if (const auto* ws = worker_of(wr); ws && isHeapVal(ws->settle)) wr->markVal(ws->settle);
    };
    add("__w_fetch_cancel", [](JSRuntime* wr, JSVal, const JSVal* a, u32 argc) -> JSVal {
        const auto* ws = worker_of(wr);
        const uint64_t handle = argc > 0 && isNum(a[0]) ? static_cast<uint64_t>(toNumber(a[0])) : 0;
        if (!ws) return JS_UNDEF;
        const auto it = ws->owner->fetch_waiters.find(handle);
        if (it == ws->owner->fetch_waiters.end() || it->second.worker != ws->id) return JS_UNDEF;
        ws->owner->fetch_waiters.erase(it);
        ws->owner->http_transport->cancel(handle, false);
        return JS_UNDEF;
    });
    add("__w_load", [](JSRuntime* wr, JSVal, const JSVal* a, u32 argc) -> JSVal {
        const auto* ws = worker_of(wr);
        if (!ws || argc < 1) return JS_NULL;
        JsHttpRequest req;
        req.url = wr->toString(a[0]);
        req.mode = "no-cors";
        req.destination = "importscripts";
        req.client_document = ws->client_document;
        req.document = ws->document;
        req.worker = &ws->client;
        JsHttpResponse res;
        return fetch_now(wr, ws->owner, req, res) ? fromPtr(TAG_STR, wr->newString(decode_text(res.body, Encoding::Utf8))) : JS_NULL;
    });
    add("__w_decode", js_decode_bytes);
    add("__w_encoding", js_encoding_name);
    add("__w_run", [](JSRuntime* wr, JSVal, const JSVal* a, u32 argc) -> JSVal {
        if (argc < 1) return JS_UNDEF;
        bool ok = false;
        {
            const std::string code = wr->toString(a[0]);
            ok = run_worker_program(*wr, code);
        }
        if (!ok) wr->throwVal(wr->thrownVal);
        return JS_UNDEF;
    });
}

// What a Worker said outside of a call from its page
void deliver_worker_messages(JSRuntime& rt, DomBridge& br, uint32_t id) {
    const auto it = br.workers.find(id);
    if (it == br.workers.end() || it->second->outbox.empty()) return;
    const std::vector<std::string> msgs = std::exchange(it->second->outbox, {});
    JSVal v[4] = {get_hook(&br, &rt, "__brwsr_worker_messages"), fromNum(id), JS_UNDEF, rt.alsContext};
    GcFrame gf{rt.gcTop, v, 4};
    rt.gcTop = &gf;
    v[2] = unpack_worker_outbox(&rt, msgs);
    const ScopedExecDeadline guard(rt, 60000.0);
    rt.alsContext = it->second->context;
    call_timer_safe(rt, v[0], &v[1], 2);
    rt.alsContext = v[3];
    if (!br.detached && (!rt.microtasks.empty() || !rt.nextTicks.empty())) drain_microtasks_safe(rt);
    rt.gcTop = gf.prev;
}

void settle_worker_fetch(JSRuntime& rt, DomBridge& br, uint32_t id, const JsHttpCompletion& c) {
    const auto it = br.workers.find(id);
    if (it == br.workers.end() || !it->second->rt) return;
    JSRuntime& wr = *it->second->rt;
    JSVal v[3] = {it->second->settle, fromNum(static_cast<double>(c.handle)), JS_NULL};
    if (!isTag(v[0], TAG_FUNC)) return;
    GcFrame gf{wr.gcTop, v, 3};
    wr.gcTop = &gf;
    if (c.ok) v[2] = make_http_response_safe(wr, c.response);
    call_worker_safe(wr, v[0], &v[1], 2);
    wr.gcTop = gf.prev;
    deliver_worker_messages(rt, br, id);
}
