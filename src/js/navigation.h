// The way of navigation.js.h to the browser, which has the entries. Part of js_engine.cc
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

// Calls a function of the built-in script, if it is there; fill(args) gives the number of arguments
template <typename Fill>
JSVal call_page_hook(DomBridge& br, JSRuntime& rt, const char* name, Fill&& fill) {
    JSVal roots[7] = {get_hook(&br, &rt, name), JS_UNDEF, JS_UNDEF, JS_UNDEF, JS_UNDEF, JS_UNDEF, JS_UNDEF};
    if (!isTag(roots[0], TAG_FUNC)) return JS_UNDEF;
    GcFrame gf{rt.gcTop, roots, 7};
    rt.gcTop = &gf;
    const u32 count = fill(&roots[1]);
    const JSVal result = rt.call(roots[0], rt.globalThisVal, &roots[1], count);
    rt.gcTop = gf.prev;
    return result;
}

// An element that starts a navigation is named only to scripts of its own document
JSVal source_element(DomBridge& br, JSRuntime&, Node* source) {
    return source && source->owner_doc == br.doc ? wrap_node(&br, source) : JS_NULL;
}

JSVal bytes_value(JSRuntime& rt, std::string_view bytes) {
    JSTypedArray* ta = rt.newTypedArray(TA_U8, static_cast<u32>(bytes.size()));
    uint8_t* to = nullptr;
    size_t size = 0;
    if (ta_valid_bytes(ta, to, size) && size) std::memcpy(to, bytes.data(), size);
    return fromPtr(TAG_TYPED, ta);
}

std::string_view bytes_of(JSVal v) {
    uint8_t* data = nullptr;
    size_t size = 0;
    if (!isTag(v, TAG_TYPED) || !ta_valid_bytes(asPtr<JSTypedArray>(v), data, size)) return {};
    return {reinterpret_cast<const char*>(data), size};
}

// [name, value or bytes, name of a file or null, its type, ...]
JSVal entries_of_form(JSRuntime& rt, const std::vector<FormEntry>& entries) {
    JSVal list = fromPtr(TAG_ARR, rt.newArray(0));
    GcFrame gf{rt.gcTop, &list, 1};
    rt.gcTop = &gf;
    for (const FormEntry& e : entries) {
        const auto add = [&](JSVal v) { rt.arrAppend(asPtr<JSArray>(list), v); };
        add(fromPtr(TAG_STR, rt.newString(e.name)));
        add(e.file ? bytes_value(rt, e.value) : fromPtr(TAG_STR, rt.newString(e.value)));
        add(e.file ? fromPtr(TAG_STR, rt.newString(e.file_name)) : JS_NULL);
        add(e.file ? fromPtr(TAG_STR, rt.newString(e.type)) : JS_NULL);
    }
    rt.gcTop = gf.prev;
    return list;
}

void init_navigation(DomBridge* b) {
    JSRuntime* rt = b->rt;
    if (b->worker) return;
    static constexpr auto handlers = [](DomBridge* br) { return br && !br->detached ? br->navigation : nullptr; };
    // window.stop(), of a frame with its element
    set_hook(b, rt, "__brwsr_stop", make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        auto* h = handlers(br);
        if (h && h->stop) h->stop(argc ? unwrap_node(r, a[0]) : br->window ? window_element(*br->engine, br->window) : nullptr);
        return JS_UNDEF;
    }, "__brwsr_stop"));
    if (b->window) return; // frames have no entries of their own yet
    static constexpr auto add_entry = [](JSRuntime* r, JSVal list, const JsEngine::NavigationEntry& e) {
        const auto add = [&](JSVal v) { r->arrAppend(asPtr<JSArray>(list), v); };
        add(fromPtr(TAG_STR, r->newString(e.key)));
        add(fromPtr(TAG_STR, r->newString(e.id)));
        add(e.hidden && !e.same_document ? JS_NULL : fromPtr(TAG_STR, r->newString(e.url)));
        add(e.same_document ? JS_TRUE : JS_FALSE);
    };
    // undefined, or the state of the entry as __brwsr_nav_pack() made it
    static constexpr auto state_of = [](JSRuntime* r, JsEngine::NavigationHandlers& h, std::string_view id) {
        const std::string* state = h.state(id);
        return state && !state->empty() ? bytes_value(*r, *state) : JS_UNDEF;
    };
    // [index of the one that is shown, then for each: key, id, address or null, whether it is of this document]
    set_hook(b, rt, "__brwsr_nav_entries", make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal*, u32) -> JSVal {
        std::vector<JsEngine::NavigationEntry> entries;
        auto* h = handlers(get_bridge(r));
        const int at = h && h->entries ? h->entries(entries) : -1;
        JSVal list = fromPtr(TAG_ARR, r->newArray(0));
        GcFrame gf{r->gcTop, &list, 1};
        r->gcTop = &gf;
            r->arrAppend(asPtr<JSArray>(list), fromNum(at));
        for (const auto& e : entries) add_entry(r, list, e);
        r->gcTop = gf.prev;
        return list;
    }, "__brwsr_nav_entries"));
    set_hook(b, rt, "__brwsr_nav_state", make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* h = handlers(get_bridge(r));
        return h && h->state && argc ? state_of(r, *h, r->toString(a[0])) : JS_UNDEF;
    }, "__brwsr_nav_state"));
    set_hook(b, rt, "__brwsr_nav_set_state", make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* h = handlers(get_bridge(r));
        if (h && h->state && argc > 1)
            if (std::string* state = h->state(r->toString(a[0]))) *state = bytes_of(a[1]);
        return JS_UNDEF;
    }, "__brwsr_nav_set_state"));
    // StructuredSerializeForStorage
    set_hook(b, rt, "__brwsr_nav_pack", make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        JSVal packed = JS_UNDEF;
        bool ok = true;
        if (argc && a[0] != JS_UNDEF) {
            std::string bytes;
            ok = clone_write(*r, a[0], get_hook(get_bridge(r), r, "__brwsr_clone_out"), bytes);
            if (ok) packed = bytes_value(*r, bytes);
        }
        if (!ok) r->throwVal(r->thrownVal);
        return packed;
    }, "__brwsr_nav_pack"));
    set_hook(b, rt, "__brwsr_nav_unpack", make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        JSVal v = JS_UNDEF;
        bool ok = true;
        {
            const std::string bytes(argc ? bytes_of(a[0]) : std::string_view());
            if (!bytes.empty()) ok = clone_read(*r, bytes, get_hook(get_bridge(r), r, "__brwsr_clone_in"), v);
        }
        if (!ok) r->throwVal(r->thrownVal);
        return v;
    }, "__brwsr_nav_unpack"));
    // [kind, then for the entry that the page came with, and for the one before if its origin is the same: key, id, address, of this document, state]
    set_hook(b, rt, "__brwsr_nav_activation", make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal*, u32) -> JSVal {
        auto* h = handlers(get_bridge(r));
        if (!h || !h->arrival) return JS_NULL;
        const JsEngine::Arrival from = h->arrival();
        JSVal list = fromPtr(TAG_ARR, r->newArray(0));
        GcFrame gf{r->gcTop, &list, 1};
        r->gcTop = &gf;
            r->arrAppend(asPtr<JSArray>(list), fromPtr(TAG_STR, r->newString(from.kind)));
        for (const JsEngine::NavigationEntry* e : {&from.entry, from.from ? &*from.from : nullptr}) {
            if (!e) break;
            add_entry(r, list, *e);
            r->arrAppend(asPtr<JSArray>(list), state_of(r, *h, e->id));
        }
        r->gcTop = gf.prev;
        return list;
    }, "__brwsr_nav_activation"));
    // (key of the entry, whether its event was sent already)
    set_hook(b, rt, "__brwsr_nav_traverse", make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        if (auto* h = handlers(get_bridge(r)); h && h->travel && argc) h->travel(r->toString(a[0]), argc > 1 && a[1] == JS_TRUE);
        return JS_UNDEF;
    }, "__brwsr_nav_traverse"));
    set_hook(b, rt, "__brwsr_nav_scroll", make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        if (auto* h = handlers(get_bridge(r)); h && h->scroll) h->scroll(argc && a[0] == JS_TRUE);
        return JS_UNDEF;
    }, "__brwsr_nav_scroll"));
    set_hook(b, rt, "__brwsr_nav_focus", make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* h = handlers(get_bridge(r));
        return fromNum(h && h->focus ? static_cast<double>(h->focus(argc && a[0] == JS_TRUE)) : 0.0);
    }, "__brwsr_nav_focus"));
    set_hook(b, rt, "__brwsr_nav_user", make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* h = handlers(get_bridge(r));
        return h && h->activation && h->activation(argc && a[0] == JS_TRUE) ? JS_TRUE : JS_FALSE;
    }, "__brwsr_nav_user"));
    // HTML 7.2.4: Location replaces the entry until the page is loaded, unless the user acts in the document of the script
    set_hook(b, rt, "__brwsr_nav_replaces", make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal*, u32) -> JSVal {
        DomBridge* br = get_bridge(r);
        auto* h = handlers(br);
        if (!h || !h->loading || !h->loading()) return JS_FALSE;
        const auto it = br->engine->activated.find(context_document_id(r, br));
        return it == br->engine->activated.end() || vmNowMs() - it->second >= kTransientActivationMs ? JS_TRUE : JS_FALSE;
    }, "__brwsr_nav_replaces"));
    set_hook(b, rt, "__brwsr_nav_busy", make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal*, u32) -> JSVal {
        auto* h = handlers(get_bridge(r));
        return !h || (h->unloading && h->unloading()) ? JS_TRUE : JS_FALSE;
    }, "__brwsr_nav_busy"));
    // "Extract error information": [message, file, line, column]
    set_hook(b, rt, "__brwsr_nav_error_place", make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        JSVal roots[2] = {argc ? a[0] : JS_UNDEF, fromPtr(TAG_ARR, r->newArray(0))};
        GcFrame gf{r->gcTop, roots, 2};
        r->gcTop = &gf;
        std::string file;
        u32 line = 0, column = 0;
        if (!r->errorPlace(roots[0], file, line, column)) file.clear(), line = column = 0;
        const std::string message = uncaught_message(*r, "Uncaught ", roots[0]);
        JSArray* out = asPtr<JSArray>(roots[1]);
        r->arrAppend(out, fromPtr(TAG_STR, r->newString(message)));
        r->arrAppend(out, fromPtr(TAG_STR, r->newString(file)));
        r->arrAppend(out, fromNum(line));
        r->arrAppend(out, fromNum(column));
        r->gcTop = gf.prev;
        return roots[1];
    }, "__brwsr_nav_error_place"));
}
