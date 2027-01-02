// What the browser knows for navigator.js.h: secure context, activation by the user, sizes of the storage. Part of js_engine.cc
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

constexpr double kTransientActivationMs = 5000.0; // HTML leaves it to the browser, "at most a few seconds"

uint32_t shown_document_id(const EngineState& e, const Document& doc) {
    return &doc == e.page->doc ? e.page->root_document : static_cast<uint32_t>(doc.root->id);
}

void activate_below(EngineState& e, const Document& doc, const std::string& origin, double now) {
    for (const Node* frame : child_frames(&doc)) {
        const Document* inner = frame->iframe_doc.get();
        if (!inner || !inner->root) continue;
        if (origin_of_document(e, inner) == origin) e.activated[shown_document_id(e, *inner)] = now;
        activate_below(e, *inner, origin, now);
    }
}

// HTML 6.4.2 "activation notification": the document, those around it, and those of its origin inside
void note_activation(EngineState& e, const Document& doc) {
    if (!e.page || !doc.root) return;
    const double now = vmNowMs();
    e.activated[shown_document_id(e, doc)] = now;
    const Document* around = &doc;
    for (uint32_t window = 0; window_of_document(e, around, window) && window && window_parent(e, window, window);) {
        around = window_document(e, window);
        if (!around) break;
        e.activated[shown_document_id(e, *around)] = now;
    }
    if (const std::string origin = origin_of_document(e, &doc); !origin.empty()) activate_below(e, doc, origin, now);
}

void init_navigator(DomBridge* b) {
    JSRuntime* rt = b->rt;
    const auto hook = [&](const char* name, JSVal (*fn)(JSRuntime*, JSVal, const JSVal*, u32)) { set_hook(b, rt, name, make_native_fn(rt, fn, name)); };
    // HTML "secure context": the address of the page decides, also for its frames and Workers
    set_hook(b, rt, "__brwsr_secure", is_trustworthy_url(Url::parse(document_url(b, 0))) ? JS_TRUE : JS_FALSE);

    hook("__brwsr_same_site", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        return argc > 1 && urls_same_site(Url::parse(r->toString(a[0])), Url::parse(r->toString(a[1]))) ? JS_TRUE : JS_FALSE;
    });

    // Of a document: 0 never, 1 has been, 2 is active
    hook("__brwsr_user_activation", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        const auto* br = get_bridge(r);
        if (!br || br->detached) return fromNum(0);
        const auto it = br->engine->activated.find(document_argument(r, br, a, argc));
        return fromNum(it == br->engine->activated.end() ? 0 : vmNowMs() - it->second < kTransientActivationMs ? 2 : 1);
    });

    // For a document: [bytes in localStorage, most bytes of all, bytes of IndexedDB], undefined without storage
    hook("__brwsr_storage_sizes", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        const StorageKey key = br && !br->detached && br->storage ? storage_key(br, argc && isNum(a[0]) ? responsible_document_id(br, document_argument(r, br, a, argc)) : context_document_id(r, br)) : StorageKey();
        if (key.empty()) return JS_UNDEF;
        idb::Area& area = idb_area(*br, key);
        const OriginFile file(origin_place(key, "idb"));
        const uint64_t local = br->storage->local(key, origin_place(key, "ls")).bytes_used(), others = file.group_bytes();
        const uint64_t room = OriginFile::kGroupBytes - std::min<uint64_t>(OriginFile::kGroupBytes, others) + local;
        JSVal list = fromPtr(TAG_ARR, r->newArray(0));
        GcFrame gf{r->gcTop, &list, 1};
        r->gcTop = &gf;
        for (const double n : {static_cast<double>(local), static_cast<double>(std::min<uint64_t>(StorageArea::kQuotaBytes + idb::Area::quota_bytes, file.has_group() ? room : UINT64_MAX)),
                               static_cast<double>(area.bytes_used())})
            r->arrAppend(asPtr<JSArray>(list), fromNum(n));
        r->gcTop = gf.prev;
        return list;
    });
}
