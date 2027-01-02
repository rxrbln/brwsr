// IndexedDB between the scripts and the store: keys, key paths and values as bytes, and the tasks of the events
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
//
// Included by js_engine.cc only, inside its unnamed namespace: rivr's types exist in no other translation unit.

#pragma once

// False if a script threw: the error is in rt.thrownVal. What fn makes must not own memory, unless it is kept outside.
template <typename F> [[gnu::noinline]] bool idb_attempt(JSRuntime& rt, F&& fn) {
    ErrFrame ef;
    rt.pushErrFrame(ef);
    if (setjmp(ef.env) == 0) {
        fn();
        rt.errTop = ef.prev;
        return true;
    }
    rt.errTop = ef.prev;
    return false;
}

// --- Parts of an ArrayBuffer that only these functions read ---

void idb_pack_num(std::string& out, uint64_t n) { out.append(reinterpret_cast<const char*>(&n), sizeof n); }
void idb_pack(std::string& out, std::string_view part) {
    idb_pack_num(out, part.size());
    out.append(part);
}

struct IdbUnpack {
    std::string_view in;
    uint64_t num() {
        uint64_t n = 0;
        if (in.size() < sizeof n) return in = {}, 0;
        std::memcpy(&n, in.data(), sizeof n);
        in.remove_prefix(sizeof n);
        return n;
    }
    std::string_view part() {
        const uint64_t n = std::min<uint64_t>(num(), in.size());
        const std::string_view p = in.substr(0, static_cast<size_t>(n));
        in.remove_prefix(p.size());
        return p;
    }
};

JSVal idb_buffer(JSRuntime* r, std::string_view bytes) { return make_array_buffer(r, reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size()); }
std::string_view idb_bytes(const JSVal* a, u32 argc, u32 n) {
    const auto* ab = n < argc && isTag(a[n], TAG_OBJ) ? asNative<JSArrayBuffer, NK_ARRAYBUFFER>(asPtr<JSObject>(a[n])) : nullptr;
    return ab && ab->data ? std::string_view(reinterpret_cast<const char*>(ab->data), ab->byteLen) : std::string_view();
}

// --- Keys: 7 "convert a value to a key", and back ---

enum class IdbKeyKind : uint8_t { Ok, Invalid, Detached };

class IdbKeyMaker {
public:
    explicit IdbKeyMaker(JSRuntime& r) : rt(r) {}

    idb::KeyWriter key;

    // Runs scripts if an array has them: call it within idb_attempt()
    IdbKeyKind make(JSVal v) {
        key = {};
        _seen.clear();
        return add(v);
    }
    std::string packed() const {
        std::string out;
        idb_pack(out, key.key);
        idb_pack(out, key.exact());
        return out;
    }

private:
    JSRuntime& rt;
    std::vector<JSVal> _seen;
    static constexpr size_t kDeepest = 2000; // arrays within arrays, as in Chromium

    IdbKeyKind add(JSVal v) {
        if (isNum(v)) {
            if (std::isnan(asNum(v))) return IdbKeyKind::Invalid;
            key.number(asNum(v));
            return IdbKeyKind::Ok;
        }
        if (isTag(v, TAG_STR)) {
            key.string(strView(asPtr<JSString>(v)));
            return IdbKeyKind::Ok;
        }
        if (isTag(v, TAG_ARR)) return list(v);
        const uint8_t* data = nullptr;
        size_t size = 0;
        if (isTag(v, TAG_TYPED)) {
            uint8_t* p = nullptr;
            JSObject* buffer = rt.getTypedBuffer(asPtr<JSTypedArray>(v));
            const auto* ab = asNative<JSArrayBuffer, NK_ARRAYBUFFER>(buffer);
            if (!ab || ab->detached) return IdbKeyKind::Detached;
            if (ab->shared) return IdbKeyKind::Invalid;
            if (ta_valid_bytes(asPtr<JSTypedArray>(v), p, size)) data = p;
        } else if (isTag(v, TAG_OBJ)) {
            JSObject* o = asPtr<JSObject>(v);
            if (const auto* d = asNative<JSDate, NK_DATE>(o)) {
                if (std::isnan(d->ms)) return IdbKeyKind::Invalid;
                key.date(d->ms);
                return IdbKeyKind::Ok;
            }
            if (const auto* ab = asNative<JSArrayBuffer, NK_ARRAYBUFFER>(o)) {
                if (ab->detached) return IdbKeyKind::Detached;
                if (ab->shared) return IdbKeyKind::Invalid;
                data = ab->data;
                size = ab->byteLen;
            } else if (const auto* dv = asNative<JSDataView, NK_DATAVIEW>(o)) {
                const auto* of = asNative<JSArrayBuffer, NK_ARRAYBUFFER>(dv->bufferObj);
                if (!of || of->detached || dv->oob) return IdbKeyKind::Detached;
                if (of->shared) return IdbKeyKind::Invalid;
                data = dv->data;
                size = dv->byteLen;
            } else {
                return IdbKeyKind::Invalid;
            }
        } else {
            return IdbKeyKind::Invalid;
        }
        key.binary(data ? std::string_view(reinterpret_cast<const char*>(data), size) : std::string_view());
        return IdbKeyKind::Ok;
    }

    IdbKeyKind list(JSVal v) {
        if (_seen.size() >= kDeepest || near_stack_limit(rt) || std::find(_seen.begin(), _seen.end(), v) != _seen.end()) return IdbKeyKind::Invalid;
        _seen.push_back(v);
        key.begin_array();
        const u32 n = asPtr<JSArray>(v)->len;
        for (u32 i = 0; i < n; ++i) {
            const JSVal at = fromNum(i);
            if (natObjHasOwn(&rt, v, &at, 1) != JS_TRUE) return IdbKeyKind::Invalid;
            JSVal item = rt.arrGetAt(asPtr<JSArray>(v), i);
            GcFrame gf{rt.gcTop, &item, 1};
            rt.gcTop = &gf;
            const IdbKeyKind kind = add(item);
            rt.gcTop = gf.prev;
            if (kind != IdbKeyKind::Ok) return kind;
        }
        key.end_array();
        _seen.pop_back();
        return IdbKeyKind::Ok;
    }
};

// The list that ends with End, or one key
JSVal idb_key_value(JSRuntime* r, idb::KeyReader& in, idb::KeyReader::Kind kind) {
    using Kind = idb::KeyReader::Kind;
    switch (kind) {
    case Kind::Number: return fromNum(in.number);
    case Kind::Date: {
        JSVal ms = fromNum(in.number);
        return r->construct(r->getProp(r->globalThisVal, r->internProp("Date")), &ms, 1);
    }
    case Kind::String: return fromPtr(TAG_STR, r->newString(in.text));
    case Kind::Binary: return idb_buffer(r, in.text);
    case Kind::Array: {
        JSVal list = fromPtr(TAG_ARR, r->newArray(0));
        GcFrame gf{r->gcTop, &list, 1};
        r->gcTop = &gf;
        for (Kind k; (k = in.next()) != Kind::End && k != Kind::Bad;) r->arrAppend(asPtr<JSArray>(list), idb_key_value(r, in, k));
        r->gcTop = gf.prev;
        return list;
    }
    case Kind::End:
    case Kind::Bad: break;
    }
    return JS_UNDEF;
}

JSVal idb_key_value(JSRuntime* r, std::string_view exact) {
    idb::KeyReader in(exact);
    const auto kind = in.next();
    return idb_key_value(r, in, kind);
}

// --- Key paths, on a value that is a copy: nothing there runs a script of the page ---

bool idb_own(JSRuntime* r, JSVal v, std::string_view name, JSVal& out) {
    JSVal key = fromPtr(TAG_STR, r->newString(name));
    GcFrame gf{r->gcTop, &key, 1};
    r->gcTop = &gf;
    const bool has = natObjHasOwn(r, v, &key, 1) == JS_TRUE;
    r->gcTop = gf.prev;
    if (has) out = r->getProp(v, r->internProp(name));
    return has;
}

// False: the path leads to nothing. The caller keeps the value.
bool idb_path_value(JSRuntime* r, JSVal v, std::string_view path, JSVal& out) {
    while (!path.empty()) {
        const size_t dot = path.find('.');
        const std::string_view name = path.substr(0, dot);
        path = dot == std::string_view::npos ? std::string_view() : path.substr(dot + 1);
        if (isTag(v, TAG_STR)) {
            if (name != "length") return false;
            v = r->getProp(v, r->internProp(name));
            continue;
        }
        if (!isTag(v, TAG_OBJ) && !isTag(v, TAG_ARR) && !isTag(v, TAG_TYPED)) return false;
        if (idb_own(r, v, name, v)) continue;
        if (name != "size" && name != "type" && name != "name" && name != "lastModified") return false;
        // Of a Blob or a File
        DomBridge* br = get_bridge(r);
        JSVal args[2] = {v, fromPtr(TAG_STR, r->newString(name))};
        v = r->call(get_hook(br, r, "__brwsr_idb_blob_part"), JS_UNDEF, args, 2);
    }
    out = v;
    return v != JS_UNDEF;
}

// path: text, or an array of them
bool idb_path_value(JSRuntime* r, JSVal v, JSVal path, JSVal& out) {
    if (isTag(path, TAG_STR)) return idb_path_value(r, v, strView(asPtr<JSString>(path)), out);
    if (!isTag(path, TAG_ARR)) return false;
    JSVal roots[2] = {fromPtr(TAG_ARR, r->newArray(0)), JS_UNDEF};
    GcFrame gf{r->gcTop, roots, 2};
    r->gcTop = &gf;
    bool all = true;
    for (u32 i = 0; all && i < asPtr<JSArray>(path)->len; ++i) {
        all = idb_path_value(r, v, strView(asPtr<JSString>(r->arrGetAt(asPtr<JSArray>(path), i))), roots[1]);
        if (all) r->arrAppend(asPtr<JSArray>(roots[0]), roots[1]);
    }
    r->gcTop = gf.prev;
    out = roots[0];
    return all;
}

bool idb_is_object(JSVal v) { return isTag(v, TAG_OBJ) || isTag(v, TAG_ARR) || isTag(v, TAG_TYPED); }

// "Check that a key could be injected into a value", and with a key the injection
bool idb_inject(JSRuntime* r, JSVal v, std::string_view path, JSVal key) {
    for (;;) {
        if (!idb_is_object(v)) return false;
        const size_t dot = path.find('.');
        const std::string_view name = path.substr(0, dot);
        if (dot == std::string_view::npos) {
            if (key != JS_UNDEF) r->setProp(v, r->internProp(name), key);
            return true;
        }
        JSVal next = JS_UNDEF;
        if (!idb_own(r, v, name, next)) {
            if (key == JS_UNDEF) return true;
            next = fromPtr(TAG_OBJ, r->newObject());
            r->setProp(v, r->internProp(name), next);
        }
        v = next;
        path.remove_prefix(dot + 1);
    }
}

// Of the value for one index, [id, path, multiEntry]
void idb_index_keys(JSRuntime* r, JSVal v, JSVal index, IdbKeyMaker& maker, idb::Area::IndexKeys& out) {
    JSArray* def = asPtr<JSArray>(index);
    out.index = static_cast<uint64_t>(asNum(r->arrGetAt(def, 0)));
    JSVal found = JS_UNDEF;
    if (!idb_path_value(r, v, r->arrGetAt(def, 1), found)) return;
    GcFrame gf{r->gcTop, &found, 1};
    r->gcTop = &gf;
    const auto add = [&](JSVal k) {
        if (maker.make(k) == IdbKeyKind::Ok) out.keys.emplace_back(maker.key.key, maker.key.exact());
    };
    if (isTag(found, TAG_ARR) && isTruthy(r->arrGetAt(def, 2))) {
        for (u32 i = 0; i < asPtr<JSArray>(found)->len; ++i) add(r->arrGetAt(asPtr<JSArray>(found), i));
        std::stable_sort(out.keys.begin(), out.keys.end(), [](const auto& x, const auto& y) { return x.first < y.first; });
        out.keys.erase(std::unique(out.keys.begin(), out.keys.end(), [](const auto& x, const auto& y) { return x.first == y.first; }), out.keys.end());
    } else {
        add(found);
    }
    r->gcTop = gf.prev;
}

void idb_all_index_keys(JSRuntime* r, JSVal v, JSVal indexes, IdbKeyMaker& maker, std::vector<idb::Area::IndexKeys>& out) {
    if (!isTag(indexes, TAG_ARR)) return;
    for (u32 i = 0; i < asPtr<JSArray>(indexes)->len; ++i) idb_index_keys(r, v, r->arrGetAt(asPtr<JSArray>(indexes), i), maker, out.emplace_back());
}

// --- Arguments and results ---

struct IdbCall {
    JSRuntime* r;
    DomBridge* br;
    const JSVal* a;
    u32 argc;

    JSVal arg(u32 n) const { return n < argc ? a[n] : JS_UNDEF; }
    double num(u32 n) const { return isNum(arg(n)) ? asNum(a[n]) : 0.0; }
    uint64_t id(u32 n) const { return static_cast<uint64_t>(num(n)); }
    std::string text(u32 n) const { return isTag(arg(n), TAG_STR) ? std::string(strView(asPtr<JSString>(a[n]))) : std::string(); }
    std::string_view bytes(u32 n) const { return idb_bytes(a, argc, n); }
    idb::KeyPath path(u32 n) const {
        idb::KeyPath out;
        if (isTag(arg(n), TAG_STR)) out.form = idb::KeyPath::Form::String, out.paths.push_back(text(n));
        else if (isTag(arg(n), TAG_ARR)) {
            out.form = idb::KeyPath::Form::List;
            JSArray* list = asPtr<JSArray>(a[n]);
            for (u32 i = 0; i < list->len; ++i) out.paths.push_back(r->toString(r->arrGetAt(list, i)));
        }
        return out;
    }
    // (lower, upper, flags: 1 without the lower one itself, 2 without the upper one)
    idb::Range range(u32 n) const {
        idb::Range out;
        const auto key = [&](u32 i, bool& has, std::string& to) {
            IdbUnpack in{bytes(i)};
            has = !in.in.empty();
            to = in.part();
        };
        key(n, out.has_lower, out.lower);
        key(n + 1, out.has_upper, out.upper);
        const auto flags = static_cast<uint32_t>(num(n + 2));
        out.lower_open = flags & 1;
        out.upper_open = flags & 2;
        return out;
    }
};

JSVal idb_code(idb::Area::Result result) { return fromNum(static_cast<double>(result)); }

JSVal idb_list(JSRuntime* r, JSVal* vals, size_t n) {
    GcFrame keep{r->gcTop, vals, n};
    r->gcTop = &keep;
    JSVal list = fromPtr(TAG_ARR, r->newArray(0));
    GcFrame gf{r->gcTop, &list, 1};
    r->gcTop = &gf;
    for (size_t i = 0; i < n; ++i) r->arrAppend(asPtr<JSArray>(list), vals[i]);
    r->gcTop = keep.prev;
    return list;
}

JSVal idb_path_to_js(JSRuntime* r, const idb::KeyPath& path) {
    if (path.form == idb::KeyPath::Form::None) return JS_NULL;
    if (path.form == idb::KeyPath::Form::String) return fromPtr(TAG_STR, r->newString(path.paths.empty() ? std::string_view() : std::string_view(path.paths[0])));
    JSVal list = fromPtr(TAG_ARR, r->newArray(0));
    GcFrame gf{r->gcTop, &list, 1};
    r->gcTop = &gf;
    for (const std::string& p : path.paths) r->arrAppend(asPtr<JSArray>(list), fromPtr(TAG_STR, r->newString(p)));
    r->gcTop = gf.prev;
    return list;
}

void init_indexed_db(DomBridge* b) {
    JSRuntime* rt = b->rt;
    const auto hook = [&](const char* name, JSVal (*fn)(JSRuntime*, JSVal, const JSVal*, u32)) { set_hook(b, rt, name, make_native_fn(rt, fn, name)); };

    // Of the document that runs: undefined if it has none
    hook("__brwsr_idb_area", [](JSRuntime* r, JSVal, const JSVal*, u32) -> JSVal {
        auto* br = get_bridge(r);
        const StorageKey key = br && !br->detached ? storage_key(br, context_document_id(r, br)) : StorageKey();
        if (key.empty()) return JS_UNDEF;
        const idb::Area& area = idb_area(*br, key);
        for (size_t n = 0; n < br->idb->areas.size(); ++n)
            if (br->idb->areas[n].get() == &area) return fromNum(static_cast<double>(n));
        return JS_UNDEF;
    });

    // --- Keys and values ---

    // The key as a buffer, 1 if the value is none, 2 if its buffer is detached
    hook("__brwsr_idb_key", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        JSVal out = JS_UNDEF;
        bool ok;
        {
            IdbKeyMaker maker(*r);
            IdbKeyKind kind = IdbKeyKind::Invalid;
            ok = idb_attempt(*r, [&] { kind = maker.make(argc ? a[0] : JS_UNDEF); });
            if (ok) out = kind == IdbKeyKind::Ok ? idb_buffer(r, maker.packed()) : fromNum(kind == IdbKeyKind::Detached ? 2 : 1);
        }
        if (!ok) r->throwVal(r->thrownVal);
        return out;
    });
    hook("__brwsr_idb_key_value", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        IdbUnpack in{idb_bytes(a, argc, 0)};
        const std::string key(in.part()), exact(in.part());
        return idb_key_value(r, exact.empty() ? key : exact);
    });
    hook("__brwsr_idb_cmp", [](JSRuntime*, JSVal, const JSVal* a, u32 argc) -> JSVal {
        // 1: with the primary key of a position, 2: the first one is what prepare() gave
        const double how = argc > 2 && isNum(a[2]) ? asNum(a[2]) : 0;
        IdbUnpack x{idb_bytes(a, argc, 0)}, y{idb_bytes(a, argc, 1)};
        if (how == 2) x.in = x.part();
        if (how == 1) y.part();
        const int c = x.part().compare(y.part());
        return fromNum(c < 0 ? -1 : c > 0);
    });

    // (value, key or undefined, key path, whether keys are generated, indexes): what put() stores. Without such a buffer
    // 1: the key path leads to no key, 2: it leads to nothing, 3: a key cannot be put there
    hook("__brwsr_idb_prepare", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        DomBridge* br = get_bridge(r);
        if (!br || argc < 5) return JS_UNDEF;
        JSVal roots[3] = {JS_UNDEF, JS_UNDEF, JS_UNDEF}; // the copy, its key, the result
        GcFrame gf{r->gcTop, roots, 3};
        r->gcTop = &gf;
        bool ok;
        {
            std::string bytes, key(idb_bytes(a, argc, 1));
            std::vector<idb::Area::IndexKeys> keys;
            IdbKeyMaker maker(*r);
            const bool in_line = a[2] != JS_NULL, has_indexes = isTag(a[4], TAG_ARR) && asPtr<JSArray>(a[4])->len;
            double code = 0;
            ok = clone_write(*r, a[0], get_hook(br, r, "__brwsr_clone_out"), bytes);
            if (ok && (in_line || has_indexes)) ok = clone_read(*r, bytes, get_hook(br, r, "__brwsr_clone_in"), roots[0]);
            ok = ok && idb_attempt(*r, [&] {
                if (in_line) {
                    if (idb_path_value(r, roots[0], a[2], roots[1])) {
                        if (maker.make(roots[1]) == IdbKeyKind::Ok) key = maker.packed();
                        else code = 1;
                    } else if (!isTruthy(a[3])) {
                        code = 2;
                    } else if (!idb_inject(r, roots[0], strView(asPtr<JSString>(a[2])), JS_UNDEF)) {
                        code = 3;
                    }
                }
                // With a key that is still to be made the value is not complete
                if (!code && !(in_line && key.empty())) idb_all_index_keys(r, roots[0], a[4], maker, keys);
            });
            if (ok && code) {
                roots[2] = fromNum(code);
            } else if (ok) {
                std::string out;
                idb_pack(out, key);
                idb_pack_num(out, keys.size());
                for (const auto& k : keys) {
                    idb_pack_num(out, k.index);
                    idb_pack_num(out, k.keys.size());
                    for (const auto& [ikey, exact] : k.keys) idb_pack(out, ikey), idb_pack(out, exact);
                }
                idb_pack(out, bytes);
                roots[2] = idb_buffer(r, out);
            }
        }
        r->gcTop = gf.prev;
        if (!ok) r->throwVal(r->thrownVal);
        return roots[2];
    });

    // --- Databases and connections ---

#define IDB_CALL                                                                                                                                                   \
    IdbCall c{r, get_bridge(r), a, argc};                                                                                                                          \
    if (!c.br || c.br->detached || !c.br->idb || !isNum(c.arg(0)) || c.num(0) < 0 || c.num(0) >= static_cast<double>(c.br->idb->areas.size())) return JS_UNDEF; \
    idb::Area& area = *c.br->idb->areas[c.id(0)]

    // (area, name, version or 0)
    hook("__brwsr_idb_open", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        IDB_CALL;
        return fromNum(static_cast<double>(area.open(*c.br->idb, running_document_id(r, c.br), c.text(1), c.id(2))));
    });
    hook("__brwsr_idb_delete", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        IDB_CALL;
        return fromNum(static_cast<double>(area.remove(*c.br->idb, running_document_id(r, c.br), c.text(1))));
    });
    hook("__brwsr_idb_list", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        IDB_CALL;
        return fromNum(static_cast<double>(area.list(*c.br->idb, running_document_id(r, c.br))));
    });
    hook("__brwsr_idb_databases", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        IDB_CALL;
        JSVal list = fromPtr(TAG_ARR, r->newArray(0));
        GcFrame gf{r->gcTop, &list, 1};
        r->gcTop = &gf;
        for (const auto& [name, version] : area.databases()) {
            JSVal pair[2] = {fromPtr(TAG_STR, r->newString(name)), fromNum(static_cast<double>(version))};
            r->arrAppend(asPtr<JSArray>(list), idb_list(r, pair, 2));
        }
        r->gcTop = gf.prev;
        return list;
    });
    hook("__brwsr_idb_told", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        IDB_CALL;
        area.told(c.id(1));
        return JS_UNDEF;
    });
    hook("__brwsr_idb_answered", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        IDB_CALL;
        area.answered(c.id(1));
        return JS_UNDEF;
    });
    hook("__brwsr_idb_close", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        IDB_CALL;
        area.close(c.id(1));
        return JS_UNDEF;
    });
    // [name, version, stores as [id, name, key path, generates, indexes as [id, name, key path, unique, multiEntry]]]
    hook("__brwsr_idb_schema", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        IDB_CALL;
        const auto db = area.database(c.id(1));
        if (!db) return JS_UNDEF;
        const auto text = [&](const std::string& s) { return fromPtr(TAG_STR, r->newString(s)); };
        JSVal roots[2] = {fromPtr(TAG_ARR, r->newArray(0)), JS_UNDEF};
        GcFrame gf{r->gcTop, roots, 2};
        r->gcTop = &gf;
        for (const auto& s : db->stores) {
            roots[1] = fromPtr(TAG_ARR, r->newArray(0));
            for (const auto& i : s->indexes) {
                JSVal v[5] = {fromNum(static_cast<double>(i->id)), JS_UNDEF, JS_UNDEF, i->unique ? JS_TRUE : JS_FALSE, i->multi ? JS_TRUE : JS_FALSE};
                GcFrame keep{r->gcTop, v, 5};
                r->gcTop = &keep;
                v[1] = text(i->name);
                v[2] = idb_path_to_js(r, i->path);
                r->arrAppend(asPtr<JSArray>(roots[1]), idb_list(r, v, 5));
                r->gcTop = keep.prev;
            }
            JSVal v[5] = {fromNum(static_cast<double>(s->id)), JS_UNDEF, JS_UNDEF, s->generates ? JS_TRUE : JS_FALSE, roots[1]};
            GcFrame keep{r->gcTop, v, 5};
            r->gcTop = &keep;
            v[1] = text(s->name);
            v[2] = idb_path_to_js(r, s->path);
            r->arrAppend(asPtr<JSArray>(roots[0]), idb_list(r, v, 5));
            r->gcTop = keep.prev;
        }
        JSVal v[3] = {JS_UNDEF, fromNum(static_cast<double>(db->version)), roots[0]};
        v[0] = text(db->name);
        r->gcTop = gf.prev;
        return idb_list(r, v, 3);
    });

    // --- Transactions ---

    // (area, connection, whether it writes, ids of stores, whether it is to be on the disk)
    hook("__brwsr_idb_begin", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        IDB_CALL;
        std::vector<uint64_t> scope;
        if (isTag(c.arg(3), TAG_ARR))
            for (u32 i = 0; i < asPtr<JSArray>(a[3])->len; ++i) scope.push_back(static_cast<uint64_t>(asNum(r->arrGetAt(asPtr<JSArray>(a[3]), i))));
        return fromNum(static_cast<double>(area.begin(*c.br->idb, running_document_id(r, c.br), c.id(1), isTruthy(c.arg(2)) ? idb::Mode::ReadWrite : idb::Mode::ReadOnly,
                                                       std::move(scope), isTruthy(c.arg(4)))));
    });
    hook("__brwsr_idb_commit", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        IDB_CALL;
        return idb_code(area.commit(c.id(1)));
    });
    hook("__brwsr_idb_abort", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        IDB_CALL;
        area.abort(c.id(1));
        return JS_UNDEF;
    });

    // --- Records: a number is the Result of a failure, all else is in an array ---

    // (area, transaction, store, what prepare() gave, whether it replaces, key path, indexes): [key]
    hook("__brwsr_idb_put", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        IDB_CALL;
        using Result = idb::Area::Result;
        JSVal roots[2] = {JS_UNDEF, JS_UNDEF};
        GcFrame gf{r->gcTop, roots, 2};
        r->gcTop = &gf;
        bool ok = true;
        uint64_t clash = 0; // the index
        Result result = Result::Ok;
        {
            IdbUnpack in{c.bytes(3)};
            const std::string_view key = in.part();
            std::vector<idb::Area::IndexKeys> keys(static_cast<size_t>(in.num()));
            for (auto& k : keys) {
                k.index = in.num();
                for (uint64_t n = in.num(); n; --n) {
                    std::string ikey(in.part());
                    k.keys.emplace_back(std::move(ikey), std::string(in.part()));
                }
            }
            std::string_view value = in.part();
            std::string bytes, exact;
            IdbKeyMaker maker(*r), other(*r);
            if (key.empty()) {
                uint64_t n = 0;
                result = area.next_key(c.id(1), c.id(2), n);
                roots[1] = fromNum(static_cast<double>(n));
                maker.key.number(static_cast<double>(n));
                if (result == Result::Ok && isTag(c.arg(5), TAG_STR)) {
                    ok = clone_read(*r, value, get_hook(c.br, r, "__brwsr_clone_in"), roots[0]) && idb_attempt(*r, [&] {
                             idb_inject(r, roots[0], strView(asPtr<JSString>(a[5])), roots[1]);
                             idb_all_index_keys(r, roots[0], c.arg(6), other, keys);
                         }) &&
                         clone_write(*r, roots[0], get_hook(c.br, r, "__brwsr_clone_out"), bytes);
                    value = bytes;
                }
            } else {
                IdbUnpack of{key};
                const std::string_view plain = of.part(), with_zero = of.part();
                maker.key = idb::KeyWriter::of(plain, with_zero);
            }
            if (ok && result == Result::Ok) result = area.put(c.id(1), c.id(2), maker.key, value, keys, isTruthy(c.arg(4)), clash);
            if (ok && result == Result::Ok && !key.empty()) {
                exact = maker.key.exact();
                roots[1] = idb_key_value(r, exact.empty() ? maker.key.key : exact);
            }
        }
        r->gcTop = gf.prev;
        if (!ok) r->throwVal(r->thrownVal);
        if (result == Result::NotUnique) return fromNum(-static_cast<double>(clash));
        return result == Result::Ok ? idb_list(r, &roots[1], 1) : idb_code(result);
    });

    // (area, transaction, store, index or 0, lower, upper, flags, direction, with the value, position, not before this key, and this
    // primary key, how many entries on): [position, key, primary key, value, primary key as a buffer], or nothing in it
    hook("__brwsr_idb_seek", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        IDB_CALL;
        using Result = idb::Area::Result;
        JSVal v[5] = {JS_UNDEF, JS_UNDEF, JS_UNDEF, JS_UNDEF, JS_UNDEF};
        GcFrame gf{r->gcTop, v, 5};
        r->gcTop = &gf;
        bool ok = true, any = false;
        Result result;
        {
            idb::Seek seek;
            seek.range = c.range(4);
            seek.direction = static_cast<idb::Seek::Direction>(static_cast<uint8_t>(c.num(7)));
            seek.with_value = isTruthy(c.arg(8));
            IdbUnpack from{c.bytes(9)}, to{c.bytes(10)}, to_primary{c.bytes(11)};
            seek.has_from = !from.in.empty();
            seek.from = from.part();
            seek.from_primary = from.part();
            seek.to = to.part();
            seek.to_primary = to_primary.part();
            seek.count = c.argc > 12 ? static_cast<uint32_t>(c.num(12)) : 1;
            idb::Found found;
            result = area.find(c.id(1), c.id(2), c.id(3), seek, found);
            any = result == Result::Ok && found.any;
            if (any) {
                const std::string& primary = c.id(3) ? found.at_primary : found.at;
                std::string primary_key;
                idb_pack(primary_key, primary);
                idb_pack(primary_key, found.primary == primary ? std::string_view() : std::string_view(found.primary));
                v[4] = idb_buffer(r, primary_key);
                std::string at;
                idb_pack(at, found.at);
                idb_pack(at, found.at_primary);
                v[0] = idb_buffer(r, at);
                v[1] = idb_key_value(r, found.key);
                v[2] = idb_key_value(r, found.primary);
                if (seek.with_value) ok = clone_read(*r, found.value, get_hook(c.br, r, "__brwsr_clone_in"), v[3]);
            }
        }
        r->gcTop = gf.prev;
        if (!ok) r->throwVal(r->thrownVal);
        return result == Result::Ok ? idb_list(r, v, any ? 5 : 0) : idb_code(result);
    });

    // (area, transaction, store, index or 0, lower, upper, flags, how many or 0, values instead of keys): [list]
    hook("__brwsr_idb_all", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        IDB_CALL;
        using Result = idb::Area::Result;
        JSVal roots[2] = {fromPtr(TAG_ARR, r->newArray(0)), JS_UNDEF};
        GcFrame gf{r->gcTop, roots, 2};
        r->gcTop = &gf;
        bool ok = true;
        Result result = Result::Ok;
        {
            idb::Seek seek;
            seek.range = c.range(4);
            seek.with_value = isTruthy(c.arg(8));
            idb::Found found;
            const uint64_t most = c.num(7) > 0 ? c.id(7) : UINT64_MAX;
            for (uint64_t n = 0; ok && n < most; ++n) {
                result = area.find(c.id(1), c.id(2), c.id(3), seek, found);
                if (result != Result::Ok || !found.any) break;
                if (seek.with_value) ok = clone_read(*r, found.value, get_hook(c.br, r, "__brwsr_clone_in"), roots[1]);
                else roots[1] = idb_key_value(r, found.primary);
                if (ok) r->arrAppend(asPtr<JSArray>(roots[0]), roots[1]);
                seek.has_from = true;
                seek.from.swap(found.at);
                seek.from_primary.swap(found.at_primary);
            }
        }
        r->gcTop = gf.prev;
        if (!ok) r->throwVal(r->thrownVal);
        return result == Result::Ok ? idb_list(r, roots, 1) : idb_code(result);
    });
    hook("__brwsr_idb_count", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        IDB_CALL;
        uint64_t n = 0;
        const auto result = area.count(c.id(1), c.id(2), c.id(3), c.range(4), n);
        JSVal v = fromNum(static_cast<double>(n));
        return result == idb::Area::Result::Ok ? idb_list(r, &v, 1) : idb_code(result);
    });
    hook("__brwsr_idb_erase", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        IDB_CALL;
        return idb_code(c.argc > 3 ? area.erase(c.id(1), c.id(2), c.range(3)) : area.clear(c.id(1), c.id(2)));
    });

    // --- Stores and indexes ---

    hook("__brwsr_idb_id", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        IDB_CALL;
        return fromNum(static_cast<double>(area.new_id()));
    });
    // (area, transaction, id, name, key path, generates, next key)
    hook("__brwsr_idb_create_store", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        IDB_CALL;
        return idb_code(area.create_store(c.id(1), c.id(2), c.text(3), c.path(4), isTruthy(c.arg(5)), c.num(6) >= 1 ? c.id(6) : 1));
    });
    // (area, transaction, store, index or 0)
    hook("__brwsr_idb_drop", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        IDB_CALL;
        return idb_code(c.id(3) ? area.drop_index(c.id(1), c.id(2), c.id(3)) : area.drop_store(c.id(1), c.id(2)));
    });
    hook("__brwsr_idb_rename", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        IDB_CALL;
        return idb_code(c.id(3) ? area.rename_index(c.id(1), c.id(2), c.id(3), c.text(4)) : area.rename_store(c.id(1), c.id(2), c.text(4)));
    });
    // (area, transaction, store, [id, key path, multiEntry], name, unique), with the records there are
    hook("__brwsr_idb_create_index", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        IDB_CALL;
        using Result = idb::Area::Result;
        if (!isTag(c.arg(3), TAG_ARR)) return JS_UNDEF;
        const JSVal def[3] = {r->arrGetAt(asPtr<JSArray>(a[3]), 0), r->arrGetAt(asPtr<JSArray>(a[3]), 1), r->arrGetAt(asPtr<JSArray>(a[3]), 2)};
        JSVal value = JS_UNDEF;
        GcFrame gf{r->gcTop, &value, 1};
        r->gcTop = &gf;
        bool ok = true;
        Result result;
        {
            result = area.create_index(c.id(1), c.id(2), static_cast<uint64_t>(asNum(def[0])), c.text(4), IdbCall{r, c.br, def, 3}.path(1), isTruthy(c.arg(5)), isTruthy(def[2]));
            idb::Seek seek;
            seek.with_value = true;
            idb::Found found;
            IdbKeyMaker maker(*r);
            while (ok && result == Result::Ok) {
                result = area.find(c.id(1), c.id(2), 0, seek, found);
                if (result != Result::Ok || !found.any) break;
                idb::Area::IndexKeys keys;
                ok = clone_read(*r, found.value, get_hook(c.br, r, "__brwsr_clone_in"), value) && idb_attempt(*r, [&] { idb_index_keys(r, value, a[3], maker, keys); });
                if (ok) result = area.index_record(c.id(1), c.id(2), found.at, keys);
                seek.has_from = true;
                seek.from.swap(found.at);
            }
        }
        r->gcTop = gf.prev;
        if (!ok) r->throwVal(r->thrownVal);
        return result == Result::NotUnique ? fromNum(-asNum(def[0])) : idb_code(result);
    });

    // --- A file of an older version ---

    hook("__brwsr_idb_legacy", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        IDB_CALL;
        return fromPtr(TAG_STR, r->newString(area.legacy()));
    });
    hook("__brwsr_idb_import", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        IDB_CALL;
        return fromNum(static_cast<double>(area.import_database(c.text(1), c.id(2))));
    });
    hook("__brwsr_idb_imported", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        IDB_CALL;
        area.end_import(isTruthy(c.arg(1)));
        return JS_UNDEF;
    });
#undef IDB_CALL

    hook("__brwsr_idb_document", [](JSRuntime* r, JSVal, const JSVal*, u32) -> JSVal {
        const auto* br = get_bridge(r);
        return br ? fromNum(running_document_id(r, br)) : JS_UNDEF;
    });
    // (document, function): calls it as the window of the document would, whose interfaces the objects are then of
    hook("__brwsr_idb_in", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        const auto* br = get_bridge(r);
        if (!br || argc < 2 || !isNum(a[0])) return JS_UNDEF;
        const auto of = br->frame_scopes.find(static_cast<uint32_t>(asNum(a[0])));
        const JSRuntime::ScopeSwitch scope(r, of == br->frame_scopes.end() ? u32{0} : of->second);
        return r->call(a[1], JS_UNDEF, nullptr, 0);
    });
    // Whether the prelude has a task for __brwsr_idb_next
    hook("__brwsr_idb_ready", [](JSRuntime* r, JSVal, const JSVal* a, u32 argc) -> JSVal {
        if (auto* br = get_bridge(r)) br->idb_ready = argc && isTruthy(a[0]);
        return JS_UNDEF;
    });
    // Whether nothing but the microtask that asks is left of this task
    hook("__brwsr_idb_last_microtask", [](JSRuntime* r, JSVal, const JSVal*, u32) -> JSVal { return r->microtasks.empty() && r->nextTicks.empty() ? JS_TRUE : JS_FALSE; });
}

bool idb_has_work(const DomBridge& b) { return b.idb_ready || (b.idb && b.idb->has_events()); }

// One task: the prelude says what is to be told to whom as [event, done, target, its parents], and is told how that went
void run_idb_task(DomBridge& b, const char* name, JSVal* args, u32 argc) {
    JSRuntime& rt = *b.rt;
    const ScopedExecDeadline deadline(rt);
    JSVal roots[2] = {JS_UNDEF, JS_UNDEF};
    GcFrame keep{rt.gcTop, args, argc}, gf{&keep, roots, 2};
    rt.gcTop = &gf;
    std::vector<JSVal> path;
    JSVal how[2] = {JS_TRUE, JS_FALSE}; // whether a listener failed, also by the time limit, and preventDefault()
    run_guarded(rt, b, [&] {
        roots[0] = rt.call(get_hook(&b, &rt, name), rt.globalThisVal, args, argc);
        if (b.detached || !isTag(roots[0], TAG_ARR)) return;
        JSArray* task = asPtr<JSArray>(roots[0]);
        for (u32 i = 2; i < task->len; ++i) path.push_back(rt.arrGetAt(task, i));
        roots[1] = rt.arrGetAt(task, 1);
        const JSVal event = rt.arrGetAt(task, 0);
        const bool prevented = !path.empty() && dispatch_on_path(&rt, &b, path, event) == JS_FALSE;
        if (b.detached) return;
        if (rt.callDepth == 0) rt.drainMicrotasks();
        how[0] = isTag(event, TAG_OBJ) && isTruthy(rt.getObjProp(asPtr<JSObject>(event), event_key(&b, "threw"))) ? JS_TRUE : JS_FALSE;
        how[1] = prevented ? JS_TRUE : JS_FALSE;
    });
    if (!b.detached) {
        rt.gcTop = &gf;
        const ScopedExecDeadline rest(rt); // the listeners may have used up all time
        run_guarded(rt, b, [&] {
            if (isTag(roots[1], TAG_FUNC)) rt.call(roots[1], JS_UNDEF, how, 2);
            if (!b.detached) rt.drainMicrotasks();
        });
    }
    rt.gcTop = keep.prev;
}

// Stops when the time is over, and after many tasks: timers and events of the page have their turn in between
void run_idb_tasks(DomBridge& b, double end_ms) {
    constexpr int kMost = 1000;
    if (b.idb) b.idb->poll();
    for (int n = 0; n < kMost && !b.detached && vmNowMs() < end_ms; ++n) {
        idb::Event e;
        uint32_t area = 0;
        if (b.idb && b.idb->take(e, area)) {
            JSVal args[7] = {fromNum(area), fromNum(static_cast<double>(e.type))};
            for (size_t i = 0; i < 5; ++i) args[2 + i] = fromNum(e.args[i]);
            run_idb_task(b, "__brwsr_idb_event", args, 7);
        } else if (b.idb_ready) {
            run_idb_task(b, "__brwsr_idb_next", nullptr, 0);
        } else {
            break;
        }
    }
}
