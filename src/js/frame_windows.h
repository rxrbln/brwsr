// What documents in different JavaScript runtimes know of each other: windows by number, messages, ports, channels
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
//
// Included by js_engine.cc only, inside its unnamed namespace. Within an engine the window of the page is 0; scripts and
// other pages know it by EngineState::number. What crosses is a message in the queue of the receiver (realm_hub.h), or
// between windows of one origin a call (far_objects.h). frame_windows.js.h has the script half.

// The frame of a window; null for the page and when the element is gone
Node* window_element(const EngineState& e, uint32_t window) {
    const auto it = e.windows.find(window);
    return it == e.windows.end() ? nullptr : it->second.element.get();
}

uint32_t enter_window(EngineState& e, Node* frame) {
    uint32_t& number = e.window_number[frame->id];
    if (!number) number = ++e.world->last_window;
    e.windows[number].element = frame;
    return number;
}

// The window that shows the document; false if none does
bool window_of_document(const EngineState& e, const Document* doc, uint32_t& window) {
    if (!doc || !doc->root || !e.page) return false;
    if (doc == e.page->doc) {
        window = 0;
        return true;
    }
    const auto it = e.window_of.find(static_cast<uint32_t>(doc->root->id));
    if (it == e.window_of.end()) return false;
    const Node* frame = window_element(e, it->second);
    window = it->second;
    return frame && frame->iframe_doc.get() == doc;
}

// False if the element or a frame around it was removed or has another document now
bool window_parent(const EngineState& e, uint32_t window, uint32_t& parent) {
    const Node* frame = window_element(e, window);
    return frame && frame->connected && window_of_document(e, static_cast<const Document*>(frame->owner_doc), parent);
}

bool window_open(const EngineState& e, uint32_t window) {
    while (window)
        if (!window_parent(e, window, window)) return false;
    return e.page != nullptr;
}

// (iframe, timer or animation frame, which of the two): it was set on the window of the frame and ends with that
JSVal own_frame_job(JSRuntime* r, JSVal, const JSVal* a, u32 argc) {
    DomBridge* b = get_bridge(r);
    if (!b || !b->engine || argc < 3) return argc > 1 ? a[1] : JS_UNDEF;
    const JSVal number = isTag(a[1], TAG_OBJ) ? r->getObjProp(asPtr<JSObject>(a[1]), hidden_prop(*r, "id")) : a[1];
    const double value = isNum(number) ? toNumber(number) : 0.0;
    if (!(value >= 1.0)) return a[1];
    const uint32_t id = static_cast<uint32_t>(value);
    EngineState& e = *b->engine;
    Node* frame = unwrap_node(r, a[0]);
    uint32_t window = 0;
    if (frame && frame->connected) window = enter_window(e, frame);
    else if (frame) {
        // Removed, but perhaps inserted again within this task
        const auto it = e.window_number.find(static_cast<uint32_t>(frame->id));
        if (it != e.window_number.end()) window = it->second;
    }
    if (!window) window = ~0u; // closed for good: ends before it runs
    if (a[2] != JS_TRUE) b->frame_timers[id] = window;
    else if (!b->frame_callbacks.empty() && b->frame_callbacks.back().id == id) b->frame_callbacks.back().window = window;
    return a[1];
}

// Ends timers and animation frames which were set on the windows of frames in this runtime
template <class Ended>
void end_frame_jobs(DomBridge& b, const Ended& ended) {
    if (!b.rt || b.detached) return;
    if (!b.frame_timers.empty()) {
        std::unordered_set<uint32_t> ids;
        for (const auto& [id, window] : b.frame_timers)
            if (ended(window)) ids.insert(id);
        for (JSTimer& tm : b.rt->timers) {
            if (!ids.erase(tm.id)) continue;
            tm.cancelled = true;
            tm.fn = tm.alsSnap = JS_UNDEF;
            tm.args.clear();
            b.frame_timers.erase(tm.id);
        }
        b.rt->cancelledTimers.insert(ids.begin(), ids.end()); // an interval in its own callback
    }
    std::erase_if(b.frame_callbacks, [&](const FrameCallback& c) { return c.window && ended(c.window); });
    for (FrameCallback& c : b.frame_running)
        if (c.window && ended(c.window)) c.fn = JS_UNDEF;
}

// Not while a callback runs: its interval is not in the list then
void forget_ended_timers(DomBridge& b) {
    if (!b.rt || b.detached || b.frame_timers.empty()) return;
    std::unordered_map<uint32_t, uint32_t> live;
    for (const JSTimer& tm : b.rt->timers)
        if (const auto it = b.frame_timers.find(tm.id); it != b.frame_timers.end()) live.insert(*it);
    b.frame_timers.swap(live);
}

// Null if the window is closed or shows nothing yet
Document* window_document(const EngineState& e, uint32_t window) {
    if (!window_open(e, window)) return nullptr;
    Document* doc = window ? window_element(e, window)->iframe_doc.get() : e.page->doc;
    return doc && doc->root ? doc : nullptr;
}

// Frames in shadow trees are not among them
std::vector<Node*> child_frames(const Document* doc) {
    std::vector<Node*> out;
    if (doc && doc->_has_iframes)
        walk_nodes(doc->root.get(), false, [&](Node* n) {
            if (n->is_element() && n->tag == "iframe") out.push_back(n);
        }, false);
    return out;
}

// Empty for documents without a known address
std::string origin_of_document(const EngineState& e, const Document* doc) {
    if (!doc || !doc->root || !e.page) return {};
    const uint32_t root = static_cast<uint32_t>(doc->root->id);
    const DomBridge* b = e.bridge_of(root);
    if (!b) b = e.page;
    return origin_key(b, doc == b->doc ? b->root_document : responsible_document_id(b, root));
}

// A window of any page as scripts know it
struct WindowPlace {
    EngineState* e = nullptr; // null if it is gone
    uint32_t window = 0;
    Document* document() const { return e ? window_document(*e, window) : nullptr; }
    bool open() const { return e && (!window || window_open(*e, window)); }
};

WindowPlace window_place(EngineState& e, uint32_t number) {
    if (number == e.number) return {&e, 0};
    if (e.windows.contains(number)) return {&e, number};
    if (const auto page = e.world->pages.find(number); page != e.world->pages.end()) return {page->second, 0};
    for (const auto& [_, page] : e.world->pages)
        if (page->windows.contains(number)) return {page, number};
    return {};
}

uint32_t window_number(const EngineState& e, uint32_t window) { return window ? window : e.number; }

// HTML "target name"
std::string window_name(const EngineState& e, uint32_t window) {
    if (!window) return e.name;
    const Node* frame = window_element(e, window);
    if (!frame) return {};
    const std::string given(frame->attr("name"));
    const auto& named = e.windows.at(window).named;
    return named && named->second == given ? named->first : given;
}

void navigate_window(DomBridge* b, uint32_t window, const std::string& url, bool replace, bool reload, bool push_same = false) {
    if (window == 0) {
        if (b->navigate_handler && *b->navigate_handler) (*b->navigate_handler)(url, replace, reload, push_same);
    } else if (Node* frame = window_element(*b->engine, window); frame && b->frame_navigate_handler && *b->frame_navigate_handler) {
        (*b->frame_navigate_handler)(*frame, url, replace, reload);
    }
}

uint32_t window_argument(const JSVal* a, u32 argc) {
    return argc && isNum(a[0]) ? static_cast<uint32_t>(asNum(a[0])) : ~0u;
}

std::vector<uint32_t> port_list(JSRuntime* r, JSVal v) {
    std::vector<uint32_t> out;
    if (!isTag(v, TAG_ARR)) return out;
    JSArray* list = asPtr<JSArray>(v);
    out.reserve(list->len);
    for (u32 i = 0; i < list->len; ++i)
        if (const JSVal p = r->arrGetAt(list, i); isNum(p)) out.push_back(static_cast<uint32_t>(asNum(p)));
    return out;
}

JSVal number_array(JSRuntime* r, const std::vector<uint32_t>& numbers) {
    JSArray* list = r->newArray(0);
    r->arrEnsure(list, static_cast<u32>(numbers.size()));
    for (const uint32_t n : numbers) r->arrAppend(list, fromNum(n));
    return fromPtr(TAG_ARR, list);
}

// A message that moves a port writes those which wait there in between
std::string take_outgoing(DomBridge* b) {
    if (b->outgoing.empty()) return {};
    std::string bytes = std::move(b->outgoing.back());
    b->outgoing.pop_back();
    return bytes;
}

template <typename F> void each_with_origin(DomBridge* b, F&& fn) {
    const std::string origin = origin_key(b, context_document_id(b->rt, b));
    if (origin.empty() || origin.starts_with("null")) return;
    for (const auto& [_, page] : b->engine->world->pages)
        page->runtimes.each([&](RuntimeState& state) {
            DomBridge& other = state.bridge;
            if (&other != b && !other.detached && other.realm && origin_key(&other, other.root_document) == origin) fn(other, origin);
        });
}

// The window that the first argument of a hook names
WindowPlace place_argument(JSRuntime* r, const JSVal* a, u32 argc) {
    const DomBridge* b = get_bridge(r);
    return b ? window_place(*b->engine, window_argument(a, argc)) : WindowPlace{};
}

void init_frame_windows(DomBridge* b) {
    JSRuntime* rt = b->rt;
    const auto hook = [&](const char* name, JSVal (*fn)(JSRuntime*, JSVal, const JSVal*, u32)) { set_hook(b, rt, name, make_native_fn(rt, fn, name)); };
    set_hook(b, rt, "__brwsr_window", fromNum(window_number(*b->engine, b->window)));
    set_hook(b, rt, "__brwsr_in_frame", b->window ? JS_TRUE : JS_FALSE);

    // Of a window: its parent, the page for the page; undefined once it is closed
    hook("__brwsr_window_parent", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        WindowPlace at = place_argument(r, a, argc);
        if (!at.open()) return JS_UNDEF;
        if (at.window) window_parent(*at.e, at.window, at.window);
        return fromNum(window_number(*at.e, at.window));
    });
    hook("__brwsr_window_top", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        const WindowPlace at = place_argument(r, a, argc);
        return at.open() ? fromNum(at.e->number) : JS_UNDEF;
    });
    hook("__brwsr_window_closed", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        const WindowPlace at = place_argument(r, a, argc);
        return at.open() && !at.e->closing ? JS_FALSE : JS_TRUE;
    });
    hook("__brwsr_window_opener", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        const WindowPlace at = place_argument(r, a, argc);
        if (!at.open()) return JS_UNDEF;
        const uint32_t opener = at.window ? at.e->windows.at(at.window).opener : at.e->opener;
        return opener && window_place(*at.e, opener).open() ? fromNum(opener) : JS_UNDEF;
    });
    hook("__brwsr_window_disown", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        if (const WindowPlace at = place_argument(r, a, argc); at.open()) (at.window ? at.e->windows.at(at.window).opener : at.e->opener) = 0;
        return JS_UNDEF;
    });
    // (window[, new name])
    hook("__brwsr_window_name", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        const WindowPlace at = place_argument(r, a, argc);
        if (!at.open()) return fromPtr(TAG_STR, r->newString(""));
        if (argc < 2) return fromPtr(TAG_STR, r->newString(window_name(*at.e, at.window)));
        if (!at.window) at.e->name = r->toString(a[1]);
        else at.e->windows.at(at.window).named = std::pair(r->toString(a[1]), std::string(window_element(*at.e, at.window)->attr("name")));
        return JS_UNDEF;
    });
    // (address, name, noopener, noreferrer, whether that is the name of the own window): the number of the window
    hook("__brwsr_window_open", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || br->detached || argc < 5 || !br->window_handlers || !br->window_handlers->open) return JS_UNDEF;
        const Node* from = find_node(br, running_document_id(r, br));
        if (!from && br->doc) from = br->doc->root.get();
        if (!from) return JS_UNDEF;
        EngineState& e = *br->engine;
        JsEngine::WindowAsk ask{r->toString(a[0]), r->toString(a[1]), isTruthy(a[2]), isTruthy(a[3])};
        ask.own = isTruthy(a[4]);
        if (const auto at = e.window_of.find(running_document_id(r, br)); !ask.noreferrer) ask.goes_itself = at == e.window_of.end() || at->second == br->window;
        const uint32_t to = br->window_handlers->open(*from, ask);
        const WindowPlace at = window_place(e, to);
        if (!at.e) return JS_UNDEF;
        const auto running = e.window_of.find(running_document_id(r, br));
        const uint32_t own = window_number(e, running == e.window_of.end() ? br->window : running->second);
        if (!ask.noopener && to != own) (at.window ? at.e->windows.at(at.window).opener : at.e->opener) = own;
        return fromNum(to);
    });
    // A window that is no page stays; the browser knows who may close what
    hook("__brwsr_window_close", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        const WindowPlace at = place_argument(r, a, argc);
        const auto* handlers = at.e && !at.window && !at.e->closing ? get_bridge(r)->window_handlers : nullptr;
        if (handlers && handlers->close) handlers->close(at.e->number);
        return JS_UNDEF;
    });
    hook("__brwsr_window_focus", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        const WindowPlace at = place_argument(r, a, argc);
        const auto* handlers = at.e && !at.window ? get_bridge(r)->window_handlers : nullptr;
        if (handlers && handlers->focus) handlers->focus(at.e->number);
        return JS_UNDEF;
    });
    // Of the document that runs
    hook("__brwsr_running_window", [](JSRuntime* r, JSVal, const JSVal*, u32) -> JSVal {
        const auto* br = get_bridge(r);
        const auto it = br ? br->engine->window_of.find(running_document_id(r, br)) : decltype(br->engine->window_of.end()){};
        return br ? fromNum(window_number(*br->engine, it == br->engine->window_of.end() ? br->window : it->second)) : JS_UNDEF;
    });
    hook("__brwsr_window_length", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        return fromNum(static_cast<double>(child_frames(place_argument(r, a, argc).document()).size()));
    });
    // (window, index or name): number of a child. HTML 7.2.3.5 names only those with the origin of the window, but all
    // browsers name the others too, and frames find their siblings on a page of another site by it.
    hook("__brwsr_window_child", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        const WindowPlace at = place_argument(r, a, argc);
        const Document* doc = argc >= 2 ? at.document() : nullptr;
        if (!doc) return JS_UNDEF;
        const std::vector<Node*> frames = child_frames(doc);
        if (isNum(a[1])) {
            const double i = asNum(a[1]);
            return i >= 0 && i < static_cast<double>(frames.size()) ? fromNum(enter_window(*at.e, frames[static_cast<size_t>(i)])) : JS_UNDEF;
        }
        if (!isTag(a[1], TAG_STR)) return JS_UNDEF;
        const std::string name = r->toString(a[1]);
        if (name.empty()) return JS_UNDEF;
        for (Node* f : frames)
            if (const uint32_t w = enter_window(*at.e, f); window_name(*at.e, w) == name) return fromNum(w);
        return JS_UNDEF;
    });
    // The iframe of a window that scripts of this runtime may reach, true for the window of the runtime itself
    hook("__brwsr_window_here", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        const WindowPlace at = place_argument(r, a, argc);
        if (!br || at.e != br->engine) return JS_UNDEF;
        const uint32_t w = at.window;
        if (w == br->window) return JS_TRUE;
        Node* frame = window_element(*br->engine, w);
        if (frame && !frame->iframe_doc && in_runtime(br, static_cast<const Document*>(frame->owner_doc)))
            get_or_create_iframe_doc_obj(br, r, frame); // makes the first document
        return frame && frame->iframe_doc && in_runtime(br, static_cast<const Document*>(frame->owner_doc)) && in_runtime(br, frame->iframe_doc.get())
                   ? wrap_node(br, frame) : JS_UNDEF;
    });
    // The number of the window of an iframe element
    hook("__brwsr_window_number", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        Node* frame = br && argc ? unwrap_node(r, a[0]) : nullptr;
        return frame && frame->connected ? fromNum(enter_window(*br->engine, frame)) : JS_UNDEF;
    });
    // The window of an iframe element; undefined if its document belongs to this runtime
    hook("__brwsr_window_beyond", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        Node* frame = br && argc ? unwrap_node(r, a[0]) : nullptr;
        if (!frame || !frame->connected) return JS_UNDEF;
        get_or_create_iframe_doc_obj(br, r, frame); // makes the first document
        if (!frame->iframe_doc) return JS_UNDEF;
        return in_runtime(br, frame->iframe_doc.get()) && is_iframe_same_origin(br, frame) ? JS_UNDEF : fromNum(enter_window(*br->engine, frame));
    });
    // (window, url, replace, reload)
    hook("__brwsr_window_navigate", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || br->detached || argc < 2) return JS_UNDEF;
        const WindowPlace at = place_argument(r, a, argc);
        const std::string url = r->toString(a[1]);
        const bool replace = argc > 2 && isTruthy(a[2]);
        if (!at.open()) return JS_UNDEF;
        if (at.e == br->engine) navigate_window(br, at.window, url, replace, argc > 3 && isTruthy(a[3]));
        else if (br->window_handlers && br->window_handlers->navigate) br->window_handlers->navigate(at.e->number, at.window ? window_element(*at.e, at.window) : nullptr, url, replace);
        return JS_UNDEF;
    });

    // (value, buffers): serializes the message that the next post takes, and detaches the buffers
    hook("__brwsr_message_write", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || argc < 1) return JS_UNDEF;
        JSVal roots[2] = {a[0], argc > 1 ? a[1] : JS_UNDEF};
        GcFrame gf{r->gcTop, roots, 2};
        r->gcTop = &gf;
        check_transfer(r, roots[1]);
        bool ok;
        {
            std::string bytes;
            ok = clone_write(*r, roots[0], get_hook(br, r, "__brwsr_clone_out"), bytes);
            if (ok) br->outgoing.push_back(std::move(bytes));
        }
        if (!ok) r->throwVal(r->thrownVal);
        detach_transferred(r, roots[1]);
        r->gcTop = gf.prev;
        return JS_UNDEF;
    });
    // The value of the message being delivered, once
    hook("__brwsr_message_read", [](JSRuntime* r, JSVal, const JSVal*, u32) -> JSVal {
        auto* br = get_bridge(r);
        if (!br) return JS_UNDEF;
        JSVal v = JS_UNDEF;
        bool ok;
        {
            const std::string bytes = std::move(br->incoming);
            br->incoming.clear();
            ok = clone_read(*r, bytes, get_hook(br, r, "__brwsr_clone_in"), v);
        }
        if (!ok) r->throwVal(r->thrownVal);
        return v;
    });
    // (window, target origin, ports)
    hook("__brwsr_message_to_window", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || argc < 3) return JS_UNDEF;
        EngineState& e = *br->engine;
        const uint32_t sender = context_document_id(r, br);
        WindowMessage m{{take_outgoing(br), port_list(r, a[2])}, origin_key(br, sender), r->toString(a[1]), window_number(e, br->window), 0};
        if (sender != br->root_document && isNum(r->alsContext))
            if (const auto it = e.window_of.find(document_of_context(r->alsContext)); it != e.window_of.end()) m.source = it->second;
        const WindowPlace at = place_argument(r, a, argc);
        const Document* doc = at.document();
        if (!e.hub.release(br->realm, m.message.ports)) return JS_UNDEF;
        m.document = doc ? static_cast<uint32_t>(doc->root->id) : 0u;
        const DomBridge* to = doc ? at.e->bridge_of(m.document) : nullptr;
        e.hub.post(to ? to->realm : 0u, std::move(m));
        return JS_UNDEF;
    });
    // Whether another runtime has documents of this origin
    hook("__brwsr_origin_elsewhere", [](JSRuntime* r, JSVal, const JSVal*, u32) -> JSVal {
        bool found = false;
        if (auto* br = get_bridge(r)) each_with_origin(br, [&](DomBridge&, const std::string&) { found = true; });
        return found ? JS_TRUE : JS_FALSE;
    });
    // (channel name): to all of those
    hook("__brwsr_message_to_channel", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || argc < 1) return JS_UNDEF;
        const std::string bytes = take_outgoing(br), name = r->toString(a[0]);
        each_with_origin(br, [&](DomBridge& to, const std::string& origin) {
            br->engine->hub.post(to.realm, {{bytes, {}}, origin, "*", 0, 0, name});
        });
        return JS_UNDEF;
    });

    // Both ends of a new channel between runtimes, for a port that moves away
    hook("__brwsr_port_open", [](JSRuntime* r, JSVal, const JSVal*, u32) -> JSVal {
        auto* br = get_bridge(r);
        if (!br) return JS_UNDEF;
        const auto [mine, moving] = br->engine->hub.open(br->realm, br->realm);
        return number_array(r, {mine, moving});
    });
    hook("__brwsr_port_send", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (br && argc >= 2) br->engine->hub.send(br->realm, window_argument(a, argc), {take_outgoing(br), port_list(r, a[1])});
        return JS_UNDEF;
    });
    hook("__brwsr_port_start", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        if (auto* br = get_bridge(r)) br->engine->hub.start(br->realm, window_argument(a, argc));
        return JS_UNDEF;
    });
    hook("__brwsr_port_close", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        if (auto* br = get_bridge(r)) br->engine->hub.close(br->realm, window_argument(a, argc));
        return JS_UNDEF;
    });
}

// Runs one task of the runtime: a hook of the prelude and the microtasks after it
void run_message_task(DomBridge& b, const char* hook, JSVal* args, u32 argc) {
    JSRuntime& rt = *b.rt;
    const ScopedExecDeadline deadline(rt);
    GcFrame gf{rt.gcTop, args, argc};
    rt.gcTop = &gf;
    run_guarded(rt, b, [&] {
        const JSVal fn = get_hook(&b, &rt, hook);
        if (isTag(fn, TAG_FUNC)) {
            ErrFrame ef;
            rt.pushErrFrame(ef);
            if (setjmp(ef.env) == 0) rt.call(fn, rt.globalThisVal, args, argc);
            else if (!rt.execTimedOut) std::fprintf(stderr, "[js-hook] %s: %s\n", hook, uncaught_message(rt, "", rt.thrownVal).c_str()); // a fault of ours
            rt.errTop = ef.prev;
        }
        if (!b.detached) rt.drainMicrotasks();
    });
    rt.gcTop = gf.prev;
}

// The target may have changed since it was sent
bool still_wanted(const EngineState& e, const WindowMessage& m, const Document*& doc) {
    if (!m.channel.empty()) return true;
    const auto it = e.window_of.find(m.document);
    const bool page = e.page && e.page->doc && e.page->doc->root && e.page->doc->root->id == m.document;
    doc = page ? e.page->doc : it == e.window_of.end() ? nullptr : window_document(e, it->second);
    if (!doc || doc->root->id != m.document) return false;
    return m.wanted == "*" || (!m.wanted.empty() && m.wanted == origin_of_document(e, doc));
}

// The messages that wait now; those sent meanwhile come with the next tick. Stops when the time is over.
void deliver_messages(DomBridge& b, double end_ms) {
    EngineState& e = *b.engine;
    JSRuntime* rt = b.rt;
    const uint32_t realm = b.realm;
    for (const uint32_t ended : std::exchange(b.far_ended, {})) {
        JSVal arg = fromNum(ended);
        run_message_task(b, "__brwsr_far_ended", &arg, 1);
    }
    if (std::exchange(b.resized, false)) {
        JSVal args[2] = {fromNum(b.vw), fromNum(b.vh)};
        run_message_task(b, "__brwsr_frame_resized", args, 2);
    }
    for (const uint32_t window : std::exchange(b.resized_windows, {})) {
        Node* frame = window_element(e, window);
        if (b.detached || !frame || !frame->connected) continue;
        JSVal arg = wrap_node(&b, frame);
        run_message_task(b, "__brwsr_inner_resized", &arg, 1);
    }
    for (size_t n = e.hub.waiting(realm); n && !b.detached && vmNowMs() < end_ms; --n) {
        WindowMessage m;
        if (!e.hub.fetch(realm, m)) break;
        const Document* doc = nullptr;
        if (!still_wanted(e, m, doc)) {
            e.hub.discard(std::move(m.message));
            continue;
        }
        e.hub.claim(realm, m.message.ports);
        b.incoming = std::move(m.message.bytes);
        const std::string origin = m.origin.starts_with("null") ? "null" : m.origin;
        JSVal args[4] = {JS_UNDEF, JS_UNDEF, JS_UNDEF, JS_UNDEF};
        GcFrame gf{rt->gcTop, args, 4};
        rt->gcTop = &gf;
        args[0] = fromPtr(TAG_STR, rt->newString(origin));
        if (!m.channel.empty()) {
            args[1] = fromPtr(TAG_STR, rt->newString(m.channel));
        } else {
            uint32_t window = 0;
            window_of_document(e, doc, window);
            args[1] = fromNum(window_number(e, window));
            args[2] = fromNum(m.source);
            args[3] = number_array(rt, m.message.ports);
        }
        run_message_task(b, m.channel.empty() ? "__brwsr_window_message" : "__brwsr_channel_message", args, 4);
        rt->gcTop = gf.prev;
    }
    for (const uint32_t port : e.hub.ready(realm)) {
        RealmMessage m;
        if (b.detached || vmNowMs() >= end_ms) break;
        if (!e.hub.receive(realm, port, m)) continue;
        b.incoming = std::move(m.bytes);
        JSVal args[2] = {fromNum(port), JS_UNDEF};
        GcFrame gf{rt->gcTop, args, 2};
        rt->gcTop = &gf;
        args[1] = number_array(rt, m.ports);
        const auto maker = b.port_contexts.find(port);
        const ContextScope context(*rt, maker == b.port_contexts.end() ? rt->alsContext : maker->second);
        run_message_task(b, "__brwsr_port_message", args, 2);
        rt->gcTop = gf.prev;
    }
    if (b.detached) return;
    for (const uint32_t port : e.hub.take_ended(realm)) {
        b.port_contexts.erase(port);
        JSVal arg = fromNum(port);
        run_message_task(b, "__brwsr_port_ended", &arg, 1);
    }
}
