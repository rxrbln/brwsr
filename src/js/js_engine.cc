// Embedded rivr ES6+ SSA JIT JavaScript engine + live DOM bindings
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "js/js_engine.h"
#include "core/str.h"
#include "css/css.h"
#include "html/parser.h"

#ifdef BRWSR_HAS_RIVR_JS

// Embed rivr's ES6+ SSA JIT directly without duplicating its 45KLOC source.
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wall"
#pragma GCC diagnostic ignored "-Wextra"
#pragma GCC diagnostic ignored "-Wshadow"
#endif

#define main brwsr_rivr_jsjit_standalone_main
#include "examples/vm/jsjit.cc"
#undef main

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

namespace brwsr {

namespace {

struct EventListener {
    uint32_t    node_id = 0;
    std::string type;
    JSVal       fn = JS_UNDEF;
};

struct DomBridge {
    Document*   doc = nullptr;
    std::string url;
    int         vw = 1280, vh = 800;
    JSRuntime*  rt = nullptr;
    JSObject*   elem_proto = nullptr;
    JSObject*   doc_obj = nullptr;
    std::unordered_map<uint32_t, JSObject*> node_wrappers;
    std::vector<EventListener> listeners;
    std::unordered_map<uint32_t, std::unique_ptr<Node>> detached_nodes;
};

// Map active JSRuntime* -> DomBridge* (supports multiple JsEngine instances cleanly)
std::unordered_map<JSRuntime*, DomBridge*>& bridge_map() {
    static std::unordered_map<JSRuntime*, DomBridge*> m;
    return m;
}

DomBridge* get_bridge(JSRuntime* rt) {
    auto it = bridge_map().find(rt);
    return (it != bridge_map().end()) ? it->second : nullptr;
}

std::string camel_to_kebab(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 4);
    for (char c : s) {
        if (c >= 'A' && c <= 'Z') {
            out.push_back('-');
            out.push_back(static_cast<char>(c + ('a' - 'A')));
        } else {
            out.push_back(c);
        }
    }
    return out;
}

Node* unwrap_node(JSRuntime* rt, JSVal v) {
    DomBridge* b = get_bridge(rt);
    if (!b || !b->doc || !isTag(v, TAG_OBJ)) return nullptr;
    JSVal idv = rt->getProp(v, rt->internProp("__brwsr_nid"));
    if (!isNum(idv)) return nullptr;
    uint32_t nid = static_cast<uint32_t>(asNum(idv));
    if (Node* n = b->doc->find_by_node_id(nid)) return n;
    auto dit = b->detached_nodes.find(nid);
    return (dit != b->detached_nodes.end()) ? dit->second.get() : nullptr;
}

JSVal wrap_node(DomBridge* b, Node* n);

JSVal nat_style_set(JSRuntime* rt, JSVal, const JSVal* a, u32 argc) {
    if (argc < 3) return JS_TRUE;
    DomBridge* b = get_bridge(rt);
    if (!b || !b->doc) return JS_TRUE;
    JSVal nid_v = rt->getProp(a[0], rt->internProp("__brwsr_nid"));
    if (!isNum(nid_v)) return JS_TRUE;
    Node* n = b->doc->find_by_node_id(static_cast<uint32_t>(asNum(nid_v)));
    if (!n) {
        auto dit = b->detached_nodes.find(static_cast<uint32_t>(asNum(nid_v)));
        if (dit != b->detached_nodes.end()) n = dit->second.get();
    }
    if (!n) return JS_TRUE;

    std::string prop = camel_to_kebab(rt->toString(a[1]));
    std::string val = rt->toString(a[2]);

    auto decls = parse_inline_style(n->attr("style"));
    bool updated = false;
    for (auto& d : decls) {
        if (d.property == prop) {
            d.value = val;
            updated = true;
            break;
        }
    }
    if (!updated && !val.empty()) decls.push_back({prop, val, false});

    std::string rebuilt;
    for (const auto& d : decls) {
        if (d.value.empty()) continue;
        rebuilt += d.property + ":" + d.value + ";";
    }
    n->set_attr("style", rebuilt);
    b->doc->mark_dirty();
    return JS_TRUE;
}

JSVal nat_style_get(JSRuntime* rt, JSVal, const JSVal* a, u32 argc) {
    if (argc < 2) return fromPtr(TAG_STR, rt->emptyStr);
    DomBridge* b = get_bridge(rt);
    if (!b || !b->doc) return fromPtr(TAG_STR, rt->emptyStr);
    JSVal nid_v = rt->getProp(a[0], rt->internProp("__brwsr_nid"));
    if (!isNum(nid_v)) return fromPtr(TAG_STR, rt->emptyStr);
    Node* n = b->doc->find_by_node_id(static_cast<uint32_t>(asNum(nid_v)));
    if (!n) return fromPtr(TAG_STR, rt->emptyStr);

    std::string prop = camel_to_kebab(rt->toString(a[1]));
    for (const auto& d : parse_inline_style(n->attr("style"))) {
        if (d.property == prop) return fromPtr(TAG_STR, rt->newString(d.value));
    }
    return fromPtr(TAG_STR, rt->emptyStr);
}

JSVal make_native_fn(JSRuntime* rt, JSNativeFn fn, const char* name) {
    JSClosure* cl = rt->newClosure(nullptr, fn);
    cl->nativeName = name;
    cl->flags |= GC_PIN;
    return fromPtr(TAG_FUNC, cl);
}

JSVal make_style_proxy(DomBridge* b, uint32_t nid) {
    JSRuntime* rt = b->rt;
    JSObject* target = rt->newObject(0, rt->objProto);
    rt->setObjProp(target, rt->internProp("__brwsr_nid"), fromNum(static_cast<double>(nid)));
    JSObject* handler = rt->newObject(0, rt->objProto);
    rt->setObjProp(handler, rt->internProp("get"), make_native_fn(rt, nat_style_get, "get"));
    rt->setObjProp(handler, rt->internProp("set"), make_native_fn(rt, nat_style_set, "set"));
    JSVal args[2] = {fromPtr(TAG_OBJ, target), fromPtr(TAG_OBJ, handler)};
    return rt->construct(rt->globals[rt->internGlobal("Proxy")], args, 2);
}

JSVal make_classlist_obj(DomBridge* b, uint32_t nid) {
    JSRuntime* rt = b->rt;
    JSObject* cl = rt->newObject(0, rt->objProto);
    rt->setObjProp(cl, rt->internProp("__brwsr_nid"), fromNum(static_cast<double>(nid)));
    rt->setObjProp(cl, rt->internProp("add"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal* a, u32 n) -> JSVal {
        DomBridge* br = get_bridge(r);
        if (!br || !br->doc || !isTag(th, TAG_OBJ)) return JS_UNDEF;
        Node* nd = br->doc->find_by_node_id(static_cast<uint32_t>(asNum(r->getProp(th, r->internProp("__brwsr_nid")))));
        if (nd) {
            for (u32 i = 0; i < n; ++i) nd->add_class(r->toString(a[i]));
            br->doc->mark_dirty();
        }
        return JS_UNDEF;
    }, "add"));
    rt->setObjProp(cl, rt->internProp("remove"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal* a, u32 n) -> JSVal {
        DomBridge* br = get_bridge(r);
        if (!br || !br->doc || !isTag(th, TAG_OBJ)) return JS_UNDEF;
        Node* nd = br->doc->find_by_node_id(static_cast<uint32_t>(asNum(r->getProp(th, r->internProp("__brwsr_nid")))));
        if (nd) {
            for (u32 i = 0; i < n; ++i) nd->remove_class(r->toString(a[i]));
            br->doc->mark_dirty();
        }
        return JS_UNDEF;
    }, "remove"));
    rt->setObjProp(cl, rt->internProp("toggle"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal* a, u32 n) -> JSVal {
        DomBridge* br = get_bridge(r);
        if (!br || !br->doc || !isTag(th, TAG_OBJ) || n == 0) return JS_FALSE;
        Node* nd = br->doc->find_by_node_id(static_cast<uint32_t>(asNum(r->getProp(th, r->internProp("__brwsr_nid")))));
        if (!nd) return JS_FALSE;
        bool on = nd->toggle_class(r->toString(a[0]));
        br->doc->mark_dirty();
        return on ? JS_TRUE : JS_FALSE;
    }, "toggle"));
    rt->setObjProp(cl, rt->internProp("contains"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal* a, u32 n) -> JSVal {
        DomBridge* br = get_bridge(r);
        if (!br || !br->doc || !isTag(th, TAG_OBJ) || n == 0) return JS_FALSE;
        Node* nd = br->doc->find_by_node_id(static_cast<uint32_t>(asNum(r->getProp(th, r->internProp("__brwsr_nid")))));
        return (nd && nd->has_class(r->toString(a[0]))) ? JS_TRUE : JS_FALSE;
    }, "contains"));
    return fromPtr(TAG_OBJ, cl);
}

JSVal wrap_node_array(DomBridge* b, const std::vector<Node*>& nodes) {
    JSArray* arr = b->rt->newArray(static_cast<u32>(nodes.size()));
    for (size_t i = 0; i < nodes.size(); ++i)
        arr->data[i] = wrap_node(b, nodes[i]);
    return fromPtr(TAG_ARR, arr);
}

JSVal wrap_node(DomBridge* b, Node* n) {
    if (!b || !n) return JS_NULL;
    auto it = b->node_wrappers.find(n->id);
    if (it != b->node_wrappers.end()) return fromPtr(TAG_OBJ, it->second);

    JSRuntime* rt = b->rt;
    JSObject* o = rt->newObject(0, b->elem_proto);
    o->flags |= GC_PIN;
    rt->setObjProp(o, rt->internProp("__brwsr_nid"), fromNum(static_cast<double>(n->id)));
    rt->setObjProp(o, rt->internProp("style"), make_style_proxy(b, n->id));
    rt->setObjProp(o, rt->internProp("classList"), make_classlist_obj(b, n->id));
    b->node_wrappers[n->id] = o;
    return fromPtr(TAG_OBJ, o);
}

void init_dom_bindings(DomBridge* b) {
    JSRuntime* rt = b->rt;

    // Element.prototype
    b->elem_proto = rt->newObject(0, rt->objProto);
    b->elem_proto->flags |= GC_PIN;

    auto def_acc = [&](JSObject* obj, const char* name, JSNativeFn get_fn, JSNativeFn set_fn) {
        u32 pid = rt->internProp(name);
        if (get_fn) rt->defineAccessor(obj, pid, make_native_fn(rt, get_fn, name), false);
        if (set_fn) rt->defineAccessor(obj, pid, make_native_fn(rt, set_fn, name), true);
    };

    def_acc(b->elem_proto, "tagName",
        [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
            Node* n = unwrap_node(r, th);
            if (!n) return fromPtr(TAG_STR, r->emptyStr);
            std::string up = n->tag;
            for (char& c : up) if (c >= 'a' && c <= 'z') c = static_cast<char>(c - ('a' - 'A'));
            return fromPtr(TAG_STR, r->newString(up));
        }, nullptr);

    def_acc(b->elem_proto, "id",
        [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
            Node* n = unwrap_node(r, th);
            return fromPtr(TAG_STR, n ? r->newString(n->id_attr()) : r->emptyStr);
        },
        [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
            if (Node* n = unwrap_node(r, th); n && argc > 0) {
                n->set_attr("id", r->toString(a[0]));
                if (auto* br = get_bridge(r); br && br->doc) br->doc->mark_dirty();
            }
            return JS_UNDEF;
        });

    def_acc(b->elem_proto, "className",
        [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
            Node* n = unwrap_node(r, th);
            return fromPtr(TAG_STR, n ? r->newString(n->attr("class")) : r->emptyStr);
        },
        [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
            if (Node* n = unwrap_node(r, th); n && argc > 0) {
                n->set_attr("class", r->toString(a[0]));
                if (auto* br = get_bridge(r); br && br->doc) br->doc->mark_dirty();
            }
            return JS_UNDEF;
        });

    def_acc(b->elem_proto, "textContent",
        [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
            Node* n = unwrap_node(r, th);
            return fromPtr(TAG_STR, n ? r->newString(n->text_content()) : r->emptyStr);
        },
        [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
            if (Node* n = unwrap_node(r, th); n && argc > 0) {
                n->set_text_content(r->toString(a[0]));
                if (auto* br = get_bridge(r); br && br->doc) br->doc->mark_dirty();
            }
            return JS_UNDEF;
        });

    def_acc(b->elem_proto, "innerText",
        [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
            Node* n = unwrap_node(r, th);
            return fromPtr(TAG_STR, n ? r->newString(n->text_content()) : r->emptyStr);
        },
        [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
            if (Node* n = unwrap_node(r, th); n && argc > 0) {
                n->set_text_content(r->toString(a[0]));
                if (auto* br = get_bridge(r); br && br->doc) br->doc->mark_dirty();
            }
            return JS_UNDEF;
        });

    def_acc(b->elem_proto, "innerHTML",
        [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
            Node* n = unwrap_node(r, th);
            return fromPtr(TAG_STR, n ? r->newString(n->text_content()) : r->emptyStr);
        },
        [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
            auto* br = get_bridge(r);
            if (Node* n = unwrap_node(r, th); n && br && br->doc && argc > 0) {
                parse_html_fragment(*br->doc, n, r->toString(a[0]));
            }
            return JS_UNDEF;
        });

    def_acc(b->elem_proto, "value",
        [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
            Node* n = unwrap_node(r, th);
            return fromPtr(TAG_STR, n ? r->newString(n->attr("value")) : r->emptyStr);
        },
        [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
            if (Node* n = unwrap_node(r, th); n && argc > 0) {
                n->set_attr("value", r->toString(a[0]));
                if (auto* br = get_bridge(r); br && br->doc) br->doc->mark_dirty();
            }
            return JS_UNDEF;
        });

    def_acc(b->elem_proto, "parentElement",
        [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
            Node* n = unwrap_node(r, th);
            auto* br = get_bridge(r);
            return (n && n->parent && n->parent->is_element()) ? wrap_node(br, n->parent) : JS_NULL;
        }, nullptr);

    def_acc(b->elem_proto, "children",
        [](JSRuntime* r, JSVal th, const JSVal*, u32) -> JSVal {
            Node* n = unwrap_node(r, th);
            auto* br = get_bridge(r);
            std::vector<Node*> chs;
            if (n) {
                for (const auto& c : n->children)
                    if (c->is_element()) chs.push_back(c.get());
            }
            return wrap_node_array(br, chs);
        }, nullptr);

    rt->setObjProp(b->elem_proto, rt->internProp("getAttribute"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
        Node* n = unwrap_node(r, th);
        if (!n || argc == 0) return JS_NULL;
        std::string k = r->toString(a[0]);
        if (!n->has_attr(k)) return JS_NULL;
        return fromPtr(TAG_STR, r->newString(n->attr(k)));
    }, "getAttribute"));

    rt->setObjProp(b->elem_proto, rt->internProp("setAttribute"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
        Node* n = unwrap_node(r, th);
        if (n && argc >= 2) {
            n->set_attr(r->toString(a[0]), r->toString(a[1]));
            if (auto* br = get_bridge(r); br && br->doc) br->doc->mark_dirty();
        }
        return JS_UNDEF;
    }, "setAttribute"));

    rt->setObjProp(b->elem_proto, rt->internProp("removeAttribute"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
        Node* n = unwrap_node(r, th);
        if (n && argc >= 1) {
            n->remove_attr(r->toString(a[0]));
            if (auto* br = get_bridge(r); br && br->doc) br->doc->mark_dirty();
        }
        return JS_UNDEF;
    }, "removeAttribute"));

    rt->setObjProp(b->elem_proto, rt->internProp("appendChild"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        Node* parent = unwrap_node(r, th);
        if (!br || !parent || argc == 0 || !isTag(a[0], TAG_OBJ)) return JS_NULL;
        JSVal nid_v = r->getProp(a[0], r->internProp("__brwsr_nid"));
        if (!isNum(nid_v)) return JS_NULL;
        uint32_t cid = static_cast<uint32_t>(asNum(nid_v));
        auto dit = br->detached_nodes.find(cid);
        if (dit != br->detached_nodes.end()) {
            auto owned = std::move(dit->second);
            br->detached_nodes.erase(dit);
            parent->append_child(std::move(owned));
            if (br->doc) br->doc->mark_dirty();
        }
        return a[0];
    }, "appendChild"));

    rt->setObjProp(b->elem_proto, rt->internProp("removeChild"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        Node* parent = unwrap_node(r, th);
        Node* child = (argc > 0) ? unwrap_node(r, a[0]) : nullptr;
        if (br && parent && child) {
            if (auto owned = parent->remove_child(child)) {
                uint32_t cid = owned->id;
                br->detached_nodes[cid] = std::move(owned);
                if (br->doc) br->doc->mark_dirty();
                return a[0];
            }
        }
        return JS_NULL;
    }, "removeChild"));

    rt->setObjProp(b->elem_proto, rt->internProp("querySelector"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        Node* n = unwrap_node(r, th);
        if (!br || !n || argc == 0) return JS_NULL;
        return wrap_node(br, query_selector(n, r->toString(a[0])));
    }, "querySelector"));

    rt->setObjProp(b->elem_proto, rt->internProp("querySelectorAll"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        Node* n = unwrap_node(r, th);
        if (!br || !n || argc == 0) return wrap_node_array(br, {});
        return wrap_node_array(br, query_selector_all(n, r->toString(a[0])));
    }, "querySelectorAll"));

    rt->setObjProp(b->elem_proto, rt->internProp("addEventListener"), make_native_fn(rt, [](JSRuntime* r, JSVal th, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        Node* n = unwrap_node(r, th);
        if (br && n && argc >= 2 && isTag(a[1], TAG_FUNC)) {
            asPtr<JSClosure>(a[1])->flags |= GC_PIN;
            br->listeners.push_back({n->id, r->toString(a[0]), a[1]});
        }
        return JS_UNDEF;
    }, "addEventListener"));

    // document object
    b->doc_obj = rt->newObject(0, rt->objProto);
    b->doc_obj->flags |= GC_PIN;

    def_acc(b->doc_obj, "title",
        [](JSRuntime* r, JSVal, const JSVal*, u32) -> JSVal {
            auto* br = get_bridge(r);
            return fromPtr(TAG_STR, (br && br->doc) ? r->newString(br->doc->title) : r->emptyStr);
        },
        [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
            if (auto* br = get_bridge(r); br && br->doc && argc > 0)
                br->doc->title = r->toString(a[0]);
            return JS_UNDEF;
        });

    def_acc(b->doc_obj, "body",
        [](JSRuntime* r, JSVal, const JSVal*, u32) -> JSVal {
            auto* br = get_bridge(r);
            return (br && br->doc) ? wrap_node(br, br->doc->body()) : JS_NULL;
        }, nullptr);

    def_acc(b->doc_obj, "head",
        [](JSRuntime* r, JSVal, const JSVal*, u32) -> JSVal {
            auto* br = get_bridge(r);
            return (br && br->doc) ? wrap_node(br, br->doc->head()) : JS_NULL;
        }, nullptr);

    def_acc(b->doc_obj, "documentElement",
        [](JSRuntime* r, JSVal, const JSVal*, u32) -> JSVal {
            auto* br = get_bridge(r);
            return (br && br->doc) ? wrap_node(br, br->doc->document_element()) : JS_NULL;
        }, nullptr);

    rt->setObjProp(b->doc_obj, rt->internProp("getElementById"), make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || !br->doc || argc == 0) return JS_NULL;
        return wrap_node(br, br->doc->get_element_by_id(r->toString(a[0])));
    }, "getElementById"));

    rt->setObjProp(b->doc_obj, rt->internProp("querySelector"), make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || !br->doc || argc == 0) return JS_NULL;
        return wrap_node(br, query_selector(br->doc->root.get(), r->toString(a[0])));
    }, "querySelector"));

    rt->setObjProp(b->doc_obj, rt->internProp("querySelectorAll"), make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || !br->doc || argc == 0) return wrap_node_array(br, {});
        return wrap_node_array(br, query_selector_all(br->doc->root.get(), r->toString(a[0])));
    }, "querySelectorAll"));

    rt->setObjProp(b->doc_obj, rt->internProp("getElementsByTagName"), make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || !br->doc || argc == 0) return wrap_node_array(br, {});
        return wrap_node_array(br, br->doc->get_elements_by_tag(r->toString(a[0])));
    }, "getElementsByTagName"));

    rt->setObjProp(b->doc_obj, rt->internProp("getElementsByClassName"), make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || !br->doc || argc == 0) return wrap_node_array(br, {});
        return wrap_node_array(br, br->doc->get_elements_by_class(r->toString(a[0])));
    }, "getElementsByClassName"));

    rt->setObjProp(b->doc_obj, rt->internProp("createElement"), make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || !br->doc || argc == 0) return JS_NULL;
        auto el = br->doc->create_element(r->toString(a[0]));
        Node* raw = el.get();
        uint32_t nid = raw->id;
        br->detached_nodes[nid] = std::move(el);
        return wrap_node(br, raw);
    }, "createElement"));

    rt->setObjProp(b->doc_obj, rt->internProp("createTextNode"), make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (!br || !br->doc) return JS_NULL;
        auto tn = br->doc->create_text(argc > 0 ? r->toString(a[0]) : std::string{});
        Node* raw = tn.get();
        uint32_t nid = raw->id;
        br->detached_nodes[nid] = std::move(tn);
        return wrap_node(br, raw);
    }, "createTextNode"));

    rt->setObjProp(b->doc_obj, rt->internProp("addEventListener"), make_native_fn(rt, [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        auto* br = get_bridge(r);
        if (br && argc >= 2 && isTag(a[1], TAG_FUNC)) {
            asPtr<JSClosure>(a[1])->flags |= GC_PIN;
            br->listeners.push_back({0, r->toString(a[0]), a[1]});
        }
        return JS_UNDEF;
    }, "addEventListener"));

    // Location object
    JSObject* loc = rt->newObject(0, rt->objProto);
    loc->flags |= GC_PIN;
    rt->setObjProp(loc, rt->internProp("href"), fromPtr(TAG_STR, rt->newString(b->url)));

    rt->globals[rt->internGlobal("document")] = fromPtr(TAG_OBJ, b->doc_obj);
    rt->globals[rt->internGlobal("window")] = rt->globalThisVal;
    rt->globals[rt->internGlobal("self")] = rt->globalThisVal;
    rt->globals[rt->internGlobal("location")] = fromPtr(TAG_OBJ, loc);
    rt->globals[rt->internGlobal("innerWidth")] = fromNum(static_cast<double>(b->vw));
    rt->globals[rt->internGlobal("innerHeight")] = fromNum(static_cast<double>(b->vh));
}

} // namespace

struct JsEngine::Impl {
    std::unique_ptr<JSRuntime> rt;
    DomBridge bridge;

    ~Impl() {
        if (rt) bridge_map().erase(rt.get());
    }
};

JsEngine::JsEngine() : _impl(std::make_unique<Impl>()) {}
JsEngine::~JsEngine() = default;

bool JsEngine::available() const { return true; }

void JsEngine::attach(Document* doc, const std::string& url, int vw, int vh) {
    if (_impl->rt) bridge_map().erase(_impl->rt.get());
    _impl->bridge = DomBridge{};
    _impl->rt = std::make_unique<JSRuntime>();
    _impl->rt->jitEnabled = true;
    _impl->bridge.doc = doc;
    _impl->bridge.url = url;
    _impl->bridge.vw = vw;
    _impl->bridge.vh = vh;
    _impl->bridge.rt = _impl->rt.get();
    bridge_map()[_impl->rt.get()] = &_impl->bridge;
    init_dom_bindings(&_impl->bridge);
}

bool JsEngine::eval(std::string_view code, std::string* out_result, std::string* out_error) {
    if (!_impl->rt) return false;
    JSRuntime& rt = *_impl->rt;
    ErrFrame ef;
    rt.pushErrFrame(ef);
    if (setjmp(ef.env) == 0) {
        std::string src(code);
        Parser parser(src);
        Ast* prog = parser.parseProgram();
        Compiler comp(rt);
        JSProto* p = comp.compileProgram(prog, out_result != nullptr);
        JSClosure* cl = rt.newClosure(p);
        JSVal res = rt.runFunc(cl, rt.globalThisVal, nullptr, 0);
        rt.drainMicrotasks();
        rt.errTop = ef.prev;
        if (out_result) *out_result = rt.toString(res);
        return true;
    } else {
        rt.errTop = ef.prev;
        if (out_error) {
            ErrFrame ef2;
            rt.pushErrFrame(ef2);
            if (setjmp(ef2.env) == 0) {
                *out_error = rt.toString(rt.thrownVal);
                rt.errTop = ef2.prev;
            } else {
                rt.errTop = ef2.prev;
                *out_error = "JavaScript error";
            }
        }
        return false;
    }
}

bool JsEngine::dispatch_event(Node* target, std::string_view event_type) {
    if (!_impl->rt || !_impl->bridge.doc) return false;
    JSRuntime& rt = *_impl->rt;
    bool handled = false;

    // Bubble from target up to document (id=0)
    std::vector<uint32_t> path;
    for (Node* cur = target; cur; cur = cur->parent) path.push_back(cur->id);
    path.push_back(0);

    for (uint32_t nid : path) {
        for (size_t i = 0; i < _impl->bridge.listeners.size(); ++i) {
            const auto& l = _impl->bridge.listeners[i];
            if (l.node_id != nid || l.type != event_type) continue;

            JSObject* ev = rt.newObject(0, rt.objProto);
            rt.setObjProp(ev, rt.internProp("type"), fromPtr(TAG_STR, rt.newString(event_type)));
            rt.setObjProp(ev, rt.internProp("target"), wrap_node(&_impl->bridge, target));

            JSVal arg = fromPtr(TAG_OBJ, ev);
            JSVal this_val = (nid == 0) ? fromPtr(TAG_OBJ, _impl->bridge.doc_obj)
                                        : wrap_node(&_impl->bridge, _impl->bridge.doc->find_by_node_id(nid));

            ErrFrame ef;
            rt.pushErrFrame(ef);
            if (setjmp(ef.env) == 0) {
                rt.call(l.fn, this_val, &arg, 1);
                rt.drainMicrotasks();
                rt.errTop = ef.prev;
                handled = true;
            } else {
                rt.errTop = ef.prev;
            }
        }
    }
    return handled;
}

void JsEngine::tick_timers() {
    if (!_impl->rt) return;
    JSRuntime& rt = *_impl->rt;
    ErrFrame ef;
    rt.pushErrFrame(ef);
    if (setjmp(ef.env) == 0) {
        rt.drainMicrotasks();
        rt.errTop = ef.prev;
    } else {
        rt.errTop = ef.prev;
    }
}

} // namespace brwsr

#else

namespace brwsr {

struct JsEngine::Impl {};

JsEngine::JsEngine() : _impl(std::make_unique<Impl>()) {}
JsEngine::~JsEngine() = default;
bool JsEngine::available() const { return false; }
void JsEngine::attach(Document*, const std::string&, int, int) {}
bool JsEngine::eval(std::string_view, std::string*, std::string*) { return false; }
bool JsEngine::dispatch_event(Node*, std::string_view) { return false; }
void JsEngine::tick_timers() {}

} // namespace brwsr

#endif
