// The way of dialogs.js.h to the browser, which asks the user. Part of js_engine.cc
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

void init_dialogs(DomBridge* b) {
    JSRuntime* rt = b->rt;
    // (document, kind, message, text): nothing for alert, else true or false, a string or null
    set_hook(b, rt, "__brwsr_dialog", make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (argc < 4) return JS_UNDEF;
        const std::string kind = r->toString(a[1]);
        JsEngine::DialogResult answer;
        if (br && !br->detached && br->dialogs && br->dialogs->ask) {
            const JsEngine::DialogCall call{document_argument(r, br, a, argc), kind, r->toString(a[2]), r->toString(a[3])};
            const double start = vmNowMs();
            answer = br->dialogs->ask(call);
            const double waited = vmNowMs() - start;
            dialogs_held_ms() += waited;
            if (r->execDeadlineMs > 0.0) r->execDeadlineMs += waited;
        }
        if (kind == "alert") return JS_UNDEF;
        if (kind == "confirm") return answer.accepted ? JS_TRUE : JS_FALSE;
        return answer.accepted ? fromPtr(TAG_STR, r->newString(answer.text)) : JS_NULL;
    }, "__brwsr_dialog"));
    set_hook(b, rt, "__brwsr_print", make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (br && !br->detached && br->dialogs && br->dialogs->print) br->dialogs->print(document_argument(r, br, a, argc));
        return JS_UNDEF;
    }, "__brwsr_print"));
    // (scheme, address of this origin with %s, register or unregister)
    set_hook(b, rt, "__brwsr_protocol_handler", make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (argc > 2 && br && !br->detached && br->dialogs && br->dialogs->protocol) br->dialogs->protocol(r->toString(a[0]), r->toString(a[1]), a[2] == JS_TRUE);
        return JS_UNDEF;
    }, "__brwsr_protocol_handler"));
}
