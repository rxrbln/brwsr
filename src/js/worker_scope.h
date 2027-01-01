// Dedicated Workers: a runtime of their own with a blank document that no script sees. Part of js_engine.cc
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
//
// The runtime is one of the FrameRouter, so messages, timers and requests work as for a frame of another site.
// Origin and policy are those of client_document and of the Worker's own script. worker_scope.js.h has the script half.
#pragma once

[[gnu::noinline]] bool blob_of_runtime(DomBridge* b, std::string_view url, std::string& out_data, std::string* type = nullptr) {
    if (b->detached) return false;
    JSRuntime* volatile rt_ptr = b->rt;
    const RunningScope running(*b);
    ErrFrame ef;
    rt_ptr->pushErrFrame(ef);
    if (setjmp(ef.env) == 0) {
        JSRuntime& rt = *rt_ptr;
        JSVal roots[4] = { JS_UNDEF, JS_UNDEF, JS_UNDEF, JS_UNDEF }; // map, get_fn, key, val/bobj
        GcFrame gf{rt.gcTop, roots, 4};
        rt.gcTop = &gf;
        roots[0] = get_hook(b, &rt, "__brwsr_blob_objs");
        if (isTag(roots[0], TAG_OBJ)) {
            roots[1] = rt.getProp(roots[0], rt.internProp("get"));
            if (isTag(roots[1], TAG_FUNC)) {
                roots[2] = fromPtr(TAG_STR, rt.newString(url));
                roots[3] = rt.call(roots[1], roots[0], &roots[2], 1);
                if (isTag(roots[3], TAG_OBJ)) {
                    JSVal u8 = rt.getProp(roots[3], hidden_prop(rt, "u8"));
                    std::vector<uint8_t> bytes;
                    if (extract_bytes_val(&rt, u8, bytes)) {
                        out_data.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
                        if (type) *type = rt.toString(rt.getProp(roots[3], rt.internProp("type")));
                        rt.gcTop = gf.prev;
                        rt.errTop = ef.prev;
                        return true;
                    }
                }
            }
        }
        roots[0] = get_hook(b, &rt, "__brwsr_blob_urls");
        if (isTag(roots[0], TAG_OBJ)) {
            roots[1] = rt.getProp(roots[0], rt.internProp("get"));
            if (isTag(roots[1], TAG_FUNC)) {
                if (!isTag(roots[2], TAG_STR)) roots[2] = fromPtr(TAG_STR, rt.newString(url));
                roots[3] = rt.call(roots[1], roots[0], &roots[2], 1);
                if (isTag(roots[3], TAG_STR)) {
                    out_data = rt.toString(roots[3]);
                    rt.gcTop = gf.prev;
                    rt.errTop = ef.prev;
                    return true;
                }
            }
        }
        rt.gcTop = gf.prev;
        rt.errTop = ef.prev;
    } else {
        rt_ptr->errTop = ef.prev;
    }
    return false;
}

// What a blob: address stands for, also if another document of this origin made it
bool find_blob(DomBridge* b, const std::string& address, std::string& bytes, std::string* type = nullptr) {
    const std::string url = address.substr(0, address.find('#'));
    if (!ascii_istarts_with(url, "blob:")) return false;
    bool found = blob_of_runtime(b, url, bytes, type);
    if (!found) each_with_origin(b, [&](DomBridge& other, const std::string&) { found = found || blob_of_runtime(&other, url, bytes, type); });
    return found;
}

// A request for which the scripts wait; the time on the network is not theirs
bool fetch_now(DomBridge* br, const JsHttpRequest& req, JsHttpResponse& res) {
    if (!br->http_fetcher || !*br->http_fetcher) return false;
    const std::string key = req.destination + " " + fetch_fail_key(req);
    if (fetch_is_backed_off(br, key, req)) return false;
    const double start = vmNowMs();
    const bool ok = (*br->http_fetcher)(req, res);
    if (br->rt->execDeadlineMs > 0.0) br->rt->execDeadlineMs += vmNowMs() - start;
    note_fetch_result(br, key, ok);
    return ok && res.status >= 200 && res.status < 300;
}

// Text of a script ("importscripts") or module ("module"). The policy counts for blob: as well, but the text is here.
bool load_script_text(DomBridge* br, const std::string& url, const char* destination, JsModuleText& out) {
    std::string bytes, type;
    const bool blob = find_blob(br, url, bytes, &type), alone = !br->http_fetcher || !*br->http_fetcher; // an engine without a browser has no policy
    JsHttpRequest req;
    req.url = url;
    req.mode = std::string_view(destination) == "module" ? "cors" : "no-cors";
    req.destination = destination;
    req.client_document = br->worker ? br->worker->client_document : context_document_id(br->rt, br);
    req.document = br->worker ? br->worker->document : running_document_id(br->rt, br);
    if (br->worker) req.worker = &br->worker->client;
    JsHttpResponse res;
    if (!(alone && blob) && !fetch_now(br, req, res)) return false;
    out.code = decode_text(blob ? bytes : res.body, Encoding::Utf8);
    if (!blob) {
        out.url = res.final_url;
        for (const auto& [name, value] : res.headers) if (ascii_ieq(name, "content-type")) type = value;
    }
    out.type = std::move(type);
    return true;
}

// Scripts of Workers from a server need the type of a script
bool worker_type_fits(const std::string& url, const std::string& type) {
    return (!ascii_istarts_with(url, "http:") && !ascii_istarts_with(url, "https:")) || is_valid_script_mime(type);
}

// HTML "run a worker" up to its script
bool load_worker_script(DomBridge* br, const std::string& url, WorkerScope& ws) {
    std::string text;
    const bool blob = find_blob(br, url, text);
    JsHttpRequest req;
    req.url = url;
    req.mode = "same-origin";
    req.destination = "worker";
    req.client_document = br->worker ? br->worker->client_document : context_document_id(br->rt, br);
    req.document = br->worker ? br->worker->document : running_document_id(br->rt, br);
    if (br->worker) req.worker = &br->worker->client;
    JsHttpResponse res;
    const bool alone = !br->http_fetcher || !*br->http_fetcher;
    if (!(alone && blob) && !fetch_now(br, req, res)) return false;
    std::string type;
    for (const auto& [name, value] : res.headers) if (ascii_ieq(name, "content-type")) type = value;
    if (!worker_type_fits(url, type)) return false;
    ws.document = req.document;
    ws.client_document = req.client_document;
    ws.url = blob || res.final_url.empty() ? url : res.final_url;
    ws.code = decode_text(blob ? text : res.body, Encoding::Utf8);
    const Url loaded = Url::parse(ws.url);
    const bool local = blob || (loaded.scheme != "http" && loaded.scheme != "https");
    if (local && br->worker) ws.client = br->worker->client; // a Worker in a Worker inherits
    ws.client.opaque_origin = ws.client.opaque_origin || loaded.scheme == "data";
    if (local) return true;
    ws.client.url = ws.url;
    ws.client.own_policy = true;
    for (const auto& [name, value] : res.headers) {
        if (ascii_ieq(name, "content-security-policy")) ws.client.csp = value;
        else if (ascii_ieq(name, "referrer-policy")) ws.client.referrer_policy = value;
    }
    return true;
}

// Within a script of the Worker: what it throws is left in thrownVal
[[gnu::noinline]] bool run_worker_program(JSRuntime& wr, const std::string& code, const std::string& url) {
    JSRuntime* volatile rt = &wr;
    const std::string outer = std::exchange(wr.currentParseFile, url);
    ErrFrame ef;
    rt->pushErrFrame(ef);
    if (setjmp(ef.env) != 0) {
        rt->errTop = ef.prev;
        rt->currentParseFile = outer;
        return false;
    }
    Parser parser(code, rt);
    Ast* prog = parser.parseProgram();
    reject_module_syntax(rt, prog);
    Compiler comp(*rt);
    JSProto* program = comp.compileProgram(prog, false);
    rt->currentParseFile = outer;
    rt->runFunc(rt->newClosure(program), rt->globalThisVal, nullptr, 0);
    rt->errTop = ef.prev;
    return true;
}

void init_worker_hooks(DomBridge* b) {
    JSRuntime* rt = b->rt;
    const auto hook = [&](const char* name, JSVal (*fn)(JSRuntime*, JSVal, const JSVal*, u32)) { set_hook(b, rt, name, make_native_fn(rt, fn, name)); };
    // (url, module, name): number of the port to the new Worker, 0 if its script did not load
    hook("__brwsr_worker_start", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || br->detached || argc < 3 || !br->engine->start_worker) return fromNum(0);
        auto ws = std::make_unique<WorkerScope>();
        const std::string url = r->toString(a[0]);
        ws->module = a[1] == JS_TRUE;
        ws->name = r->toString(a[2]);
        if (!load_worker_script(br, url, *ws)) return fromNum(0);
        const uint32_t port = br->engine->start_worker(*br, std::move(ws));
        if (port && isNum(r->alsContext)) br->port_contexts[port] = r->alsContext;
        return fromNum(port);
    });
    // (port): terminate()
    hook("__brwsr_worker_end", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (br && br->engine->end_worker) br->engine->end_worker(*br, window_argument(a, argc));
        return JS_UNDEF;
    });
    // [bytes, type] or null
    hook("__brwsr_blob_elsewhere", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        std::string bytes, type;
        if (!br || argc < 1 || !find_blob(br, r->toString(a[0]), bytes, &type)) return JS_NULL;
        JSVal roots[2] = {fromPtr(TAG_ARR, r->newArray(2)), JS_UNDEF};
        GcFrame gf{r->gcTop, roots, 2};
        r->gcTop = &gf;
        roots[1] = make_array_buffer(r, reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size());
        r->arrSetAt(asPtr<JSArray>(roots[0]), 0, roots[1]);
        r->arrSetAt(asPtr<JSArray>(roots[0]), 1, fromPtr(TAG_STR, r->newString(type)));
        r->gcTop = gf.prev;
        return roots[0];
    });
    if (!b->worker) return;
    set_hook(b, rt, "__brwsr_worker_port", fromNum(b->worker->port));
    set_hook(b, rt, "__brwsr_worker_name", fromPtr(TAG_STR, rt->newString(b->worker->name)));
    set_hook(b, rt, "__brwsr_worker_module", b->worker->module ? JS_TRUE : JS_FALSE);
    hook("__brwsr_worker_close", [](JSRuntime* r, JSVal, const JSVal*, u32) -> JSVal {
        if (auto* br = get_bridge(r); br && br->worker) br->worker->closing = true;
        return JS_UNDEF;
    });
    hook("__brwsr_worker_load", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        JsModuleText text;
        if (!br || !br->worker || argc < 1) return JS_NULL;
        const std::string url = r->toString(a[0]);
        if (!load_script_text(br, url, "importscripts", text) || !worker_type_fits(url, *text.type)) return JS_NULL;
        return fromPtr(TAG_STR, r->newString(text.code));
    });
    hook("__brwsr_worker_run", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        if (argc < 1) return JS_UNDEF;
        bool ok = false;
        {
            const std::string code = r->toString(a[0]), url = argc > 1 ? r->toString(a[1]) : std::string();
            ok = run_worker_program(*r, code, url);
        }
        if (!ok) r->throwVal(r->thrownVal);
        return JS_UNDEF;
    });
}
