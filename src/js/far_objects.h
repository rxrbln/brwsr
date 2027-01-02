// Calls from one JavaScript runtime into another: windows of one origin have each other's objects (HTML 7.2)
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
//
// Included by js_engine.cc only, inside its unnamed namespace. One thread runs all runtimes, so a call goes straight into
// the other one. An array of primitive values crosses each way, as bytes; far_objects.js.h says what they mean.

// The runtime with that number, of any page
std::shared_ptr<RuntimeState> far_runtime(const EngineState& e, uint32_t realm) {
    for (const auto& [_, page] : e.world->pages)
        if (auto state = page->runtimes.find(realm)) return state;
    return nullptr;
}

// Nobody else has objects of a runtime that ended
void end_realm(EngineState& e, uint32_t realm) {
    e.hub.drop(realm);
    for (const auto& [_, page] : e.world->pages)
        page->runtimes.each([&](RuntimeState& state) {
            if (state.bridge.far_peers.erase(realm)) state.bridge.far_ended.push_back(realm);
        });
}

// Replaces the bytes of a request by those of the answer. False if the runtime had no stack left for one
[[gnu::noinline]] bool far_serve(RuntimeState& to, uint32_t from, double deadline, std::string& bytes, bool& timed_out) {
    DomBridge& b = to.bridge;
    JSRuntime& rt = *to.rt;
    const RunningScope running(b);
    const ScopedExecDeadline limit(rt);
    rt.execDeadlineMs = std::min(rt.execDeadlineMs, deadline);
    const ContextScope context(rt, JS_UNDEF);
    JSVal args[2] = {fromNum(from), JS_UNDEF};
    GcFrame gf{rt.gcTop, args, 2};
    rt.gcTop = &gf;
    volatile bool answered = false;
    run_guarded(rt, b, [&] {
        if (!clone_read(rt, bytes, JS_UNDEF, args[1])) return;
        args[1] = rt.call(get_hook(&b, &rt, "__brwsr_far_serve"), rt.globalThisVal, args, 2);
        bytes.clear();
        answered = clone_write(rt, args[1], JS_UNDEF, bytes);
    });
    timed_out = rt.execTimedOut;
    rt.gcTop = gf.prev;
    return answered;
}

void init_far_objects(DomBridge* b) {
    JSRuntime* rt = b->rt;
    const auto hook = [&](const char* name, JSVal (*fn)(JSRuntime*, JSVal, const JSVal*, u32)) { set_hook(b, rt, name, make_native_fn(rt, fn, name)); };
    set_hook(b, rt, "__brwsr_realm", fromNum(b->realm));
    // Of the window: number, type, function, and options as bits: 1 capture, 2 once, 4 passive
    hook("__brwsr_window_listeners", [](JSRuntime* r, JSVal, const JSVal*, u32) -> JSVal {
        JSVal list = fromPtr(TAG_ARR, r->newArray(0));
        GcFrame gf{r->gcTop, &list, 1};
        r->gcTop = &gf;
        const DomBridge* br = get_bridge(r);
        if (const auto at = br->listeners_by_node.find(kWinNodeId); at != br->listeners_by_node.end())
            for (const auto& [_, l] : at->second) {
                if (l->removed) continue;
                r->arrAppend(asPtr<JSArray>(list), fromNum(static_cast<double>(l->seq)));
                r->arrAppend(asPtr<JSArray>(list), fromPtr(TAG_STR, r->newString(l->type)));
                r->arrAppend(asPtr<JSArray>(list), l->fn);
                r->arrAppend(asPtr<JSArray>(list), fromNum((l->capture ? 1 : 0) | (l->once ? 2 : 0) | (l->passive ? 4 : 0)));
            }
        r->gcTop = gf.prev;
        return list;
    });
    hook("__brwsr_is_constructor", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal { return argc && isConstructorVal(r, a[0]) ? JS_TRUE : JS_FALSE; });
    // (window): the runtime of its document if the script that runs may have its objects, else 0
    hook("__brwsr_far_reach", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        DomBridge* br = get_bridge(r);
        const WindowPlace at = place_argument(r, a, argc);
        const Document* doc = at.document();
        if (!doc || br->detached) return fromNum(0);
        const std::string own = origin_key(br, context_document_id(r, br));
        if (own.empty() || own.starts_with("null") || own != origin_of_document(*at.e, doc)) return fromNum(0);
        const uint32_t id = static_cast<uint32_t>(doc->root->id);
        if (at.window && !at.e->bridge_of(id) && at.e->start_frame) at.e->start_frame(window_element(*at.e, at.window));
        const DomBridge* to = at.e->bridge_of(id);
        return fromNum(to && !to->detached ? to->realm : 0u);
    });
    // (runtime, request): the answer, undefined if the runtime has ended, null if it could not answer
    hook("__brwsr_far_send", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        DomBridge* br = get_bridge(r);
        if (!br || argc < 2 || !isNum(a[0])) return JS_UNDEF;
        JSVal out = JS_NULL;
        bool ok = true, timed_out = false;
        {
            std::string bytes;
            ok = clone_write(*r, a[1], JS_UNDEF, bytes);
            const uint32_t realm = static_cast<uint32_t>(asNum(a[0]));
            const auto to = ok ? far_runtime(*br->engine, realm) : nullptr;
            if (!to || to->bridge.detached) out = JS_UNDEF;
            else {
                br->far_peers.insert(realm);
                to->bridge.far_peers.insert(br->realm);
                const double deadline = r->execDeadlineMs > 0.0 ? r->execDeadlineMs : std::numeric_limits<double>::infinity();
                if (far_serve(*to, br->realm, deadline, bytes, timed_out)) ok = clone_read(*r, bytes, JS_UNDEF, out);
            }
        }
        if (timed_out) r->execTimedOut = true;
        if (!ok) r->throwVal(r->thrownVal);
        return out;
    });
}
