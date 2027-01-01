// Module scripts (HTML 8.1.5, 8.1.6): the engine has the module records and asks for addresses and texts. Part of js_engine.cc
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

bool load_module_source(DomBridge* b, const std::string& url, JsModuleText& out) {
    if (b->worker || ascii_istarts_with(url, "blob:")) return load_script_text(b, url, "module", out);
    return b->module_fetcher && *b->module_fetcher && (*b->module_fetcher)(url, out);
}

// "Fetch a single module script": the MIME type has to fit what the import asks for
bool module_type_fits(const std::string& wanted, const std::string& type) {
    if (wanted.empty()) return is_valid_script_mime(type);
    const std::string essence = extract_mime_essence(type);
    return wanted == "css" ? essence == "text/css" : essence == "application/json" || essence == "text/json" || essence.ends_with("+json");
}

// Base URL of a script or module: its address, or the base of the document for what is written in it or has no address
std::string script_base(JSRuntime* rt, DomBridge* b, const std::string& referrer) {
    const bool has_address = is_valid_esm_specifier(referrer) && referrer.find(':') != std::string::npos;
    return has_address && (b->worker || referrer != document_address(b, running_document_id(rt, b))) ? referrer : running_base_url(rt, b);
}

// Calls f; false and the exception in `error` if it throws. f must not own anything then
template <class F>
[[gnu::noinline]] bool catch_error(JSRuntime* rt, JSVal& error, F&& f) {
    ErrFrame ef;
    rt->pushErrFrame(ef);
    if (setjmp(ef.env) == 0) {
        f();
        rt->errTop = ef.prev;
        return true;
    }
    rt->errTop = ef.prev;
    error = rt->thrownVal;
    return false;
}

// Module map of the page or of the frame with the global object `own`. Address (and type) -> id of the module, or a list with the error of its text
JSObject* module_map(DomBridge* b, JSVal own) {
    if (!isTag(own, TAG_OBJ)) return b->module_cache;
    const u32 pid = b->rt->hideProp("__brwsr_modules");
    JSVal map = b->rt->getObjProp(asPtr<JSObject>(own), pid);
    if (!isTag(map, TAG_OBJ)) {
        map = fromPtr(TAG_OBJ, b->rt->newObject(0, nullptr));
        b->rt->setObjProp(asPtr<JSObject>(own), pid, map);
    }
    return asPtr<JSObject>(map);
}

// False if the address is new; else the module, or nullptr and its error
bool known_module(DomBridge* b, const std::string& key, JSVal own, JSModule*& module, JSVal& error) {
    JSRuntime* rt = b->rt;
    const JSVal kept = rt->getObjProp(module_map(b, own), rt->internProp(key));
    module = nullptr;
    if (isTag(kept, TAG_ARR)) {
        error = rt->arrGetAt(asPtr<JSArray>(kept), 0);
        return true;
    }
    if (!isNum(kept) || !rt->modules) return false;
    const auto it = rt->modules->all.find(static_cast<u32>(asNum(kept)));
    if (it != rt->modules->all.end()) module = it->second.get();
    return module;
}

void keep_module(DomBridge* b, const std::string& key, JSVal own, const JSModule* module, JSVal error) {
    JSRuntime* rt = b->rt;
    JSVal value = module ? fromNum(module->id) : JS_UNDEF;
    GcFrame gf{rt->gcTop, &value, 1};
    rt->gcTop = &gf;
    if (!module) {
        value = fromPtr(TAG_ARR, rt->newArray(0));
        rt->arrAppend(asPtr<JSArray>(value), error);
    }
    rt->setObjProp(module_map(b, own), rt->internProp(key), value);
    rt->gcTop = gf.prev;
}

// "Create a JavaScript module script"; nullptr and the error if it does not parse. `own` and `error` are rooted
JSModule* parse_module(DomBridge* b, std::string_view src, const SourceStart& start, JSVal own, JSVal& error) {
    JSRuntime* rt = b->rt;
    JSModule* module = nullptr;
    if (!catch_error(rt, error, [&] { module = rt->parseModule(src, start.file, own); })) {
        place_syntax_error(*rt, 1, start.place);
        return nullptr;
    }
    place_source(*rt, module->src, 0, start.place);
    return module;
}

// JSON and CSS modules have only a default export
JSModule* data_module(DomBridge* b, const std::string& type, const std::string& url, std::string_view text, JSVal own, JSVal& error) {
    JSRuntime* rt = b->rt;
    JSVal roots[4] = {JS_UNDEF, JS_UNDEF, JS_UNDEF, JS_UNDEF};
    GcFrame gf{rt->gcTop, roots, 4};
    rt->gcTop = &gf;
    const bool ok = catch_error(rt, error, [&] {
        if (text.substr(0, 3) == "\xef\xbb\xbf") text.remove_prefix(3);
        roots[0] = fromPtr(TAG_STR, rt->newString(text));
        if (type == "json") {
            roots[3] = natJsonParse(rt, JS_UNDEF, roots, 1);
        } else {
            roots[1] = fromPtr(TAG_STR, rt->newString(url));
            roots[2] = get_hook(b, rt, "__brwsr_css_module");
            roots[3] = rt->call(roots[2], JS_UNDEF, roots, 2);
        }
    });
    JSModule* module = ok ? rt->newDataModule(url, {{"default", roots[3]}}, own) : nullptr;
    rt->gcTop = gf.prev;
    return module;
}

// The module of a text, which is null if it did not come; else nullptr and the error
JSModule* module_from_text(DomBridge* b, const ModuleFetch& what, const JsModuleText* text, JSVal own, JSVal& error) {
    JSRuntime* rt = b->rt;
    JSModule* module = nullptr;
    if (known_module(b, what.key, own, module, error)) return module; // came another way in the meantime
    const std::string problem = !text ? "Failed to fetch dynamically imported module: " + what.url
                              : text->type && !module_type_fits(what.type, *text->type) ? "Failed to load module script: " + what.url + " has the MIME type \"" + *text->type + "\"." : std::string();
    if (!problem.empty()) {
        error = rt->newErrorObj("TypeError", problem);
        return nullptr;
    }
    const std::string& from = text->url.empty() ? what.url : text->url;
    module = what.type.empty() ? parse_module(b, text->code, SourceStart{from}, own, error) : data_module(b, what.type, from, text->code, own, error);
    keep_module(b, what.key, own, module, error);
    return module;
}

// Asks for a module without waiting. False if it has to come at once
bool start_module_fetch(DomBridge* b, const ModuleFetch& what, u32 load) {
    if (!b->http_transport || !b->http_transport->start || (!ascii_istarts_with(what.url, "http:") && !ascii_istarts_with(what.url, "https:"))) return false;
    for (auto& [handle, waiter] : b->fetch_waiters) {
        if (!waiter.module || waiter.module->key != what.key || waiter.module->scope != what.scope) continue;
        waiter.module->loads.push_back(load);
        return true;
    }
    const uint64_t handle = b->http_transport->start(b->runtime_id, script_request(b, what.url, "module"));
    if (!handle) return false;
    FetchWaiter waiter;
    waiter.als = b->rt->alsContext;
    waiter.start_ms = vmNowMs();
    waiter.module = std::make_shared<ModuleFetch>(what);
    waiter.module->loads.push_back(load);
    b->fetch_waiters.emplace(handle, std::move(waiter));
    return true;
}

void module_arrived(DomBridge& b, const ModuleFetch& what, const JsHttpCompletion& result) {
    JSRuntime* rt = b.rt;
    const auto& open = rt->modules->loads;
    if (std::none_of(what.loads.begin(), what.loads.end(), [&](u32 load) { return open.count(load); })) return; // its document is gone
    JSVal roots[2] = {what.scope ? rt->scriptScopeObj(what.scope) : JS_UNDEF, JS_UNDEF};
    GcFrame gf{rt->gcTop, roots, 2};
    rt->gcTop = &gf;
    JsModuleText text;
    const bool ok = result.ok && result.response.status >= 200 && result.response.status < 300;
    if (ok) take_script_text(result.response, text);
    JSModule* module = module_from_text(&b, what, ok ? &text : nullptr, roots[0], roots[1]);
    for (const u32 load : what.loads) {
        if (module) rt->finishModuleLoad(load, module);
        else rt->failModuleLoad(load, roots[1]);
    }
    rt->gcTop = gf.prev;
}

// JSModuleHost::load, HostLoadImportedModule in HTML 8.1.6.7.3
void load_module(JSRuntime* rt, u32 id, const JSModuleRequest& request, const std::string& referrer, JSVal own, void*) {
    DomBridge* b = get_bridge(rt);
    JSVal roots[2] = {own, JS_UNDEF};
    GcFrame gf{rt->gcTop, roots, 2};
    rt->gcTop = &gf;
    std::string type, unknown, url;
    for (const auto& [name, value] : request.attributes) (name == "type" ? type : unknown) = name == "type" ? value : name;
    const auto fail = [&](const char* name, const std::string& text) { roots[1] = rt->newErrorObj(name, text); };
    JSModule* module = nullptr;
    if (!unknown.empty()) fail("SyntaxError", "Invalid attribute key \"" + unknown + "\".");
    else if (!type.empty() && type != "json" && (type != "css" || b->worker)) fail("TypeError", "\"" + type + "\" is not a valid module type.");
    else if (!resolve_esm_specifier(b, request.specifier, script_base(rt, b, referrer), url))
        fail("TypeError", "Failed to resolve module specifier \"" + request.specifier + "\". Relative references must start with either \"/\", \"./\", or \"../\".");
    else if (const ModuleFetch what{type.empty() ? url : type + ' ' + url, url, type, rt->scriptScopeFor(own, JS_UNDEF), {}}; !known_module(b, what.key, own, module, roots[1])) {
        // Nobody waits for import(), which has no place, and for what it needs
        if ((!request.line || !b->blocking_modules) && start_module_fetch(b, what, id)) {
            rt->gcTop = gf.prev;
            return;
        }
        JsModuleText text;
        module = module_from_text(b, what, load_module_source(b, url, text) ? &text : nullptr, own, roots[1]);
    }
    if (module) rt->finishModuleLoad(id, module);
    else rt->failModuleLoad(id, roots[1]);
    rt->gcTop = gf.prev;
}

// JSModuleHost::prepare: all that a module imports is fetched side by side
void prepare_modules(JSRuntime* rt, JSModule* module, void*) {
    DomBridge* b = get_bridge(rt);
    if (!b->module_batch_prefetcher || !*b->module_batch_prefetcher) return;
    const JSVal own = module->scope ? rt->scriptScopeObj(module->scope) : JS_UNDEF;
    const std::string base = script_base(rt, b, module->url);
    if (!b->blocking_modules) return; // load() asks for all of them without waiting
    std::vector<std::string> urls;
    for (const JSModuleRequest& request : module->requests) {
        std::string url;
        JSModule* known;
        JSVal error;
        if (request.attributes.empty() && resolve_esm_specifier(b, request.specifier, base, url) && !known_module(b, url, own, known, error) &&
            std::find(urls.begin(), urls.end(), url) == urls.end()) urls.push_back(std::move(url));
    }
    if (urls.empty()) return;
    const double t0 = vmNowMs();
    (*b->module_batch_prefetcher)(urls);
    const double dt = vmNowMs() - t0;
    if (rt->execDeadlineMs > 0.0 && dt > 5.0) rt->execDeadlineMs += dt;
}

// JSModuleHost::meta, HTML 8.1.6.7.2
void fill_import_meta(JSRuntime* rt, JSModule* module, JSObject* meta, void*) {
    JSVal roots[3] = {fromPtr(TAG_OBJ, meta), JS_UNDEF, JS_UNDEF};
    GcFrame gf{rt->gcTop, roots, 3};
    rt->gcTop = &gf;
    {
        const std::string url = script_base(rt, get_bridge(rt), module->url);
        roots[1] = fromPtr(TAG_STR, rt->newString(url));
    }
    rt->setObjProp(meta, rt->internProp("url"), roots[1]);
    JSClosure* resolve = rt->newClosure(nullptr, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        JSVal text = fromPtr(TAG_STR, r->newString(r->toString(argc ? a[0] : JS_UNDEF))); // may throw, so before the strings
        GcFrame frame{r->gcTop, &text, 1};
        r->gcTop = &frame;
        bool ok;
        {
            const std::string spec(strView(asPtr<JSString>(text)));
            std::string url;
            ok = resolve_esm_specifier(get_bridge(r), spec, strView(asPtr<JSString>(r->curNativeCl->upvals[0]->val)), url);
            text = ok ? fromPtr(TAG_STR, r->newString(url)) : r->newErrorObj("TypeError", "Failed to resolve module specifier " + spec + ": Relative references must start with either \"/\", \"./\", or \"../\".");
        }
        r->gcTop = frame.prev;
        if (!ok) r->throwVal(text);
        return text;
    }, 1);
    roots[2] = fromPtr(TAG_FUNC, resolve);
    resolve->upvals[0] = rt->newUpval(roots[1]);
    rt->setObjProp(meta, rt->internProp("resolve"), roots[2]);
    rt->gcTop = gf.prev;
}

const JSPromise* promise_state(JSVal v) { return isTag(v, TAG_OBJ) ? asNative<JSPromise, NK_PROMISE>(asPtr<JSObject>(v)) : nullptr; }

// HTML "run a module script": an error of its evaluation that comes later is reported, not an unhandled rejection
void report_when_rejected(JSRuntime* rt, JSVal evaluation) {
    JSVal roots[2] = {evaluation, JS_UNDEF};
    GcFrame gf{rt->gcTop, roots, 2};
    rt->gcTop = &gf;
    roots[1] = fromPtr(TAG_FUNC, rt->newClosure(nullptr, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        report_uncaught_error(*r, argc ? a[0] : JS_UNDEF);
        return JS_UNDEF;
    }));
    rt->promiseThen(asPtr<JSObject>(roots[0]), JS_UNDEF, roots[1]);
    rt->gcTop = gf.prev;
}
