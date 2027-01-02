// Events as native code sees them. Part of js_engine.cc; events.js.h has the classes.
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
//
// The fields of an event are properties with private keys: scripts only see the accessors of the prototypes.
#pragma once

u32 event_key(DomBridge* b, std::string_view name) {
    const auto [it, added] = b->event_keys.try_emplace(std::string(name), 0);
    if (added) it->second = b->rt->newPrivateId(it->first, JSRuntime::PRIV_FIELD);
    return it->second;
}

enum : int { kEventBubbles = 1, kEventCancelable = 2, kEventComposed = 4 };

// The caller has rooted the object. An event of the browser counts as trusted until a script sends it again.
void start_event(DomBridge& b, JSObject* ev, std::string_view type, int flags, bool of_browser) {
    JSRuntime& rt = *b.rt;
    rt.setObjProp(ev, b.pid_ev_type, fromPtr(TAG_STR, rt.newString(type)));
    rt.setObjProp(ev, b.pid_ev_bubbles, flags & kEventBubbles ? JS_TRUE : JS_FALSE);
    rt.setObjProp(ev, b.pid_ev_cancelable, flags & kEventCancelable ? JS_TRUE : JS_FALSE);
    rt.setObjProp(ev, b.pid_ev_composed, flags & kEventComposed ? JS_TRUE : JS_FALSE);
    rt.setObjProp(ev, b.pid_ev_defaultPrevented, JS_FALSE);
    rt.setObjProp(ev, b.pid_ev_target, JS_NULL);
    rt.setObjProp(ev, b.pid_ev_currentTarget, JS_NULL);
    rt.setObjProp(ev, b.pid_ev_eventPhase, fromNum(0));
    rt.setObjProp(ev, b.pid_ev_timeStamp, fromNum(vmNowMs() - rt.startTimeMs));
    rt.setObjProp(ev, b.pid_ev_stopProp, JS_FALSE);
    rt.setObjProp(ev, b.pid_ev_stopImm, JS_FALSE);
    rt.setObjProp(ev, b.pid_ev_trusted, of_browser ? JS_TRUE : JS_FALSE);
    rt.setObjProp(ev, b.pid_ev_ofBrowser, of_browser ? JS_TRUE : JS_FALSE);
    // isTrusted is the one own property of an event [LegacyUnforgeable]
    if (const JSVal getter = get_hook(&b, &rt, "__brwsr_is_trusted"); isTag(getter, TAG_FUNC)) {
        const u32 pid = rt.internProp("isTrusted");
        rt.defineAccessor(ev, pid, getter, false);
        rt.setObjSlowFlags(ev, OBJ_HAS_META);
        ObjSlabPool::markSlow(ev);
        rt.propMeta[ev][pid] = PropMeta{false, true, false};
    }
}

// Of the browser; the caller has to root it at once
JSObject* new_event(DomBridge& b, JSObject* proto, std::string_view type, int flags) {
    JSRuntime& rt = *b.rt;
    JSVal root = fromPtr(TAG_OBJ, rt.newObject(0, proto ? proto : rt.eventProto ? rt.eventProto : rt.objProto));
    GcFrame gf{rt.gcTop, &root, 1};
    rt.gcTop = &gf;
    start_event(b, asPtr<JSObject>(root), type, flags, true);
    rt.gcTop = gf.prev;
    return asPtr<JSObject>(root);
}

// Prototype of an event class of the standards, whatever a page has put in its place
JSObject* event_proto(DomBridge& b, std::string_view cls) {
    JSRuntime& rt = *b.rt;
    const JSVal all = get_hook(&b, &rt, "__brwsr_event_classes");
    const JSVal c = isTag(all, TAG_OBJ) ? rt.getProp(all, rt.internProp(std::string(cls))) : JS_UNDEF;
    const JSVal proto = isTag(c, TAG_FUNC) ? rt.getProp(c, rt.internProp("prototype")) : JS_UNDEF;
    return isTag(proto, TAG_OBJ) ? asPtr<JSObject>(proto) : nullptr;
}

bool instance_of_event(DomBridge& b, JSObject* ev, std::string_view cls) {
    JSObject* const proto = event_proto(b, cls); // events of frames have a copy of it
    for (JSObject* p = ev->proto; p && proto; p = p->proto) if (b.rt->hostOrigin(fromPtr(TAG_OBJ, p)) == fromPtr(TAG_OBJ, proto)) return true;
    return false;
}

// dispatchEvent() was called: checks the argument, and an event of a script is not trusted
JSObject* sent_event(DomBridge& b, const JSVal* a, u32 argc) {
    JSRuntime& rt = *b.rt;
    JSObject* ev = argc && isTag(a[0], TAG_OBJ) ? asPtr<JSObject>(a[0]) : nullptr;
    if (!ev || !rt.objHasOwnAny(ev, b.pid_ev_type))
        rt.throwTypeError("Failed to execute 'dispatchEvent' on 'EventTarget': parameter 1 is not of type 'Event'.");
    if (isTruthy(rt.getObjProp(ev, event_key(&b, "uninitialized"))))
        rt.throwVal(makeDomError(&rt, "InvalidStateError", "Failed to execute 'dispatchEvent' on 'EventTarget': The event provided is uninitialized."));
    const JSVal phase = rt.getObjProp(ev, b.pid_ev_eventPhase);
    if (isNum(phase) && asNum(phase) != 0.0)
        rt.throwVal(makeDomError(&rt, "InvalidStateError", "Failed to execute 'dispatchEvent' on 'EventTarget': The event is already being dispatched."));
    rt.setObjProp(ev, b.pid_ev_trusted, rt.getObjProp(ev, b.pid_ev_ofBrowser));
    rt.setObjProp(ev, b.pid_ev_ofBrowser, JS_FALSE);
    return ev;
}

void init_event_hooks(DomBridge* b) {
    JSRuntime* rt = b->rt;
    const std::pair<u32 DomBridge::*, const char*> keys[] = {
        {&DomBridge::pid_ev_type, "type"}, {&DomBridge::pid_ev_bubbles, "bubbles"}, {&DomBridge::pid_ev_cancelable, "cancelable"},
        {&DomBridge::pid_ev_composed, "composed"}, {&DomBridge::pid_ev_defaultPrevented, "defaultPrevented"}, {&DomBridge::pid_ev_target, "target"},
        {&DomBridge::pid_ev_currentTarget, "currentTarget"}, {&DomBridge::pid_ev_eventPhase, "eventPhase"}, {&DomBridge::pid_ev_timeStamp, "timeStamp"},
        {&DomBridge::pid_ev_stopProp, "stopProp"}, {&DomBridge::pid_ev_stopImm, "stopImm"}, {&DomBridge::pid_ev_composedPath, "path"},
        {&DomBridge::pid_ev_inPassive, "inPassive"}, {&DomBridge::pid_ev_trusted, "trusted"}, {&DomBridge::pid_ev_ofBrowser, "ofBrowser"}};
    for (const auto& [member, name] : keys) b->*member = event_key(b, name);
    const auto hook = [&](const char* name, JSVal (*fn)(JSRuntime*, JSVal, const JSVal*, u32)) { set_hook(b, rt, name, make_native_fn(rt, fn, name)); };
    // (event, type, flags, of the browser)
    hook("__brwsr_event_start", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (br && argc >= 4 && isTag(a[0], TAG_OBJ)) start_event(*br, asPtr<JSObject>(a[0]), r->toString(a[1]), static_cast<int>(toNumber(a[2])), a[3] == JS_TRUE);
        return JS_UNDEF;
    });
    hook("__brwsr_event_set", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (br && argc >= 3 && isTag(a[0], TAG_OBJ)) r->setObjProp(asPtr<JSObject>(a[0]), event_key(br, r->toString(a[1])), a[2]);
        return JS_UNDEF;
    });
    hook("__brwsr_event_get", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        return br && argc >= 2 && isTag(a[0], TAG_OBJ) ? r->getObjProp(asPtr<JSObject>(a[0]), event_key(br, r->toString(a[1]))) : JS_UNDEF;
    });
    hook("__brwsr_event_sent", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        if (auto* br = get_bridge(r)) sent_event(*br, a, argc);
        return JS_UNDEF;
    });
    // (name, value of events without the field): getter of an attribute
    hook("__brwsr_event_getter", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || argc < 2) return JS_UNDEF;
        const double key = event_key(br, r->toString(a[0]));
        JSClosure* cl = r->newClosure(nullptr, [](JSRuntime* rr, JSVal th, const JSVal*, u32) -> JSVal {
            const JSClosure* self = rr->curNativeCl;
            JSObject* ev = isTag(th, TAG_OBJ) ? asPtr<JSObject>(th) : nullptr;
            const u32 pid = static_cast<u32>(asNum(self->upvals[0]->val));
            if (ev && rr->objHasOwnAny(ev, pid)) return rr->getObjProp(ev, pid);
            const auto* bridge = get_bridge(rr);
            bool event = ev && bridge && rr->objHasOwnAny(ev, bridge->pid_ev_type);
            for (JSObject* p = ev ? ev->proto : nullptr; p && !event; p = p->proto) event = p == rr->eventProto; // one of the engine itself
            if (!event) rr->throwTypeError("Illegal invocation");
            return self->upvals[1]->val;
        }, 2);
        if (r->curRealm) cl->realm = r->curRealm; // of a class that this window has for itself
        JSVal root = fromPtr(TAG_FUNC, cl);
        GcFrame gf{r->gcTop, &root, 1};
        r->gcTop = &gf;
        cl->upvals[0] = r->newUpval(fromNum(key));
        cl->upvals[1] = r->newUpval(a[1]);
        r->gcTop = gf.prev;
        return root;
    });
}
