// Structured clone (HTML 2.7) by way of bytes: a value of one JavaScript runtime is written, another one builds its own copy
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
//
// Included by js_engine.cc only, inside its unnamed namespace: rivr's types exist in no other translation unit.

#pragma once

// IndexedDB keeps these bytes in files: the numbers stay, new tags go to the end
enum class CloneTag : uint8_t {
    Undefined, Null, True, False, Number, String, BigInt,
    Ref,                                                            // an object written before, by its number
    Boxed, Date, RegExp, Buffer, Typed, View, Map, Set, Array, Object, Error,
    Host,                                                           // a class of the prelude: name and state
    Port,
    Key, End,                                                       // within Array and Object; Map and Set use End alone
};

// Keeps values alive while scripts may run, however many there are
struct CloneRoots {
    JSRuntime& rt;
    std::vector<JSVal> vals;
    GcFrame frame;
    explicit CloneRoots(JSRuntime& r) : rt(r), frame{r.gcTop, nullptr, 0} { rt.gcTop = &frame; }
    ~CloneRoots() { rt.gcTop = frame.prev; }
    CloneRoots(const CloneRoots&) = delete;
    CloneRoots& operator=(const CloneRoots&) = delete;
    void push(JSVal v) {
        vals.push_back(v);
        sync();
    }

private:
    void sync() {
        frame.slots = vals.data();
        frame.count = vals.size();
    }
};

[[noreturn]] void throw_clone_error(JSRuntime& rt, std::string_view what) {
    rt.throwVal(makeDomError(&rt, "DataCloneError", what));
}

// Errors leave run() by longjmp: everything that owns memory is a member, and the object outlives the jump
class CloneWriter {
public:
    // host: prelude function which returns undefined for ordinary objects, [name, state] for classes that can be
    // cloned and [number] for a transferred port; it throws for all others
    CloneWriter(JSRuntime& r, JSVal host, std::string& out) : rt(r), _host(host), _roots(r), _out(out) {}

    void run(JSVal v) {
        value(v);
        while (!_stack.empty()) step();
    }

private:
    struct Level {
        JSVal obj = JS_UNDEF;
        CloneTag kind = CloneTag::Object;
        std::vector<u32> keys;    // Object
        std::vector<JSVal> items; // Map and Set as they were before any getter ran; keys of an Array which is not dense
        size_t next = 0;
        u32 len = 0;              // of a dense Array when it was reached
    };

    JSRuntime& rt;
    JSVal _host;
    CloneRoots _roots;
    std::string& _out;
    std::unordered_map<JSVal, uint64_t> _seen; // objects by their number; _roots keeps them alive
    std::vector<Level> _stack;
    std::string _text;

    void tag(CloneTag t) { _out.push_back(static_cast<char>(t)); }
    void num(uint64_t n) {
        for (; n >= 0x80; n >>= 7) _out.push_back(static_cast<char>(n | 0x80));
        _out.push_back(static_cast<char>(n));
    }
    void raw(const void* p, size_t n) {
        if (n) _out.append(static_cast<const char*>(p), n);
    }
    void dbl(double d) { raw(&d, sizeof d); }
    void str(std::string_view s) {
        num(s.size());
        raw(s.data(), s.size());
    }

    void open(JSVal v, CloneTag kind) {
        _stack.emplace_back();
        _stack.back().obj = v;
        _stack.back().kind = kind;
    }

    void bigint(const JSBigInt& b) {
        num(b.neg);
        num(b.len);
        raw(b.limbs, b.len * sizeof(uint32_t));
    }

    bool primitive(JSVal v) {
        if (isNum(v)) {
            tag(CloneTag::Number);
            dbl(asNum(v));
        } else if (v == JS_UNDEF || v == JS_HOLE) tag(CloneTag::Undefined);
        else if (v == JS_NULL) tag(CloneTag::Null);
        else if (v == JS_TRUE) tag(CloneTag::True);
        else if (v == JS_FALSE) tag(CloneTag::False);
        else if (isTag(v, TAG_STR)) {
            tag(CloneTag::String);
            str(strView(asPtr<JSString>(v)));
        } else if (isBigInt(v)) {
            tag(CloneTag::BigInt);
            if (isBigIntPtr(v)) bigint(*asBigIntPtr(v));
            else num(0), num(0);
        } else return false;
        return true;
    }

    void value(JSVal v) {
        if (primitive(v)) return;
        if (isSym(v)) throw_clone_error(rt, "A symbol could not be cloned.");
        if (isTag(v, TAG_FUNC)) throw_clone_error(rt, "A function could not be cloned.");
        if (const auto it = _seen.find(v); it != _seen.end()) {
            tag(CloneTag::Ref);
            num(it->second);
            return;
        }
        if (!isTag(v, TAG_OBJ) && !isTag(v, TAG_ARR) && !isTag(v, TAG_TYPED)) throw_clone_error(rt, "The value could not be cloned.");
        // An address stands for one object only as long as that object lives
        _roots.push(v);
        _seen.emplace(v, _seen.size());
        if (isTag(v, TAG_ARR)) return array(v);
        if (isTag(v, TAG_TYPED)) return typed(asPtr<JSTypedArray>(v));
        object(v);
    }

    void array(JSVal v) {
        const JSArray* a = asPtr<JSArray>(v);
        const bool dense = !(a->flags & (ARR_SPARSE | ARR_BIG_SPARSE | ARR_HAS_PROPS | ARR_RE_MATCH)) && a->len <= a->cap;
        tag(CloneTag::Array);
        num(a->len);
        num(dense);
        open(v, CloneTag::Array);
        _stack.back().len = a->len;
        if (dense) return;
        const JSVal keys = natObjectKeys(&rt, JS_UNDEF, &v, 1);
        const JSArray* k = asPtr<JSArray>(keys);
        _stack.back().items.reserve(k->len + 1u);
        for (u32 i = 0; i < k->len; ++i) {
            const JSVal s = rt.arrGetAt(const_cast<JSArray*>(k), i);
            _roots.push(s);
            _stack.back().items.push_back(s);
        }
        _stack.back().items.push_back(JS_UNDEF); // ends the list, also an empty one
    }

    void typed(JSTypedArray* t) {
        JSObject* buf = rt.getTypedBuffer(t);
        const auto* ab = asNative<JSArrayBuffer, NK_ARRAYBUFFER>(buf);
        if (!ab || (t->flags & TA_OOB)) throw_clone_error(rt, "An ArrayBuffer is detached or too short and could not be cloned.");
        tag(CloneTag::Typed);
        num(t->kind);
        num(t->byteOffset);
        num(t->flags & TA_TRACKS ? 0u : static_cast<uint64_t>(t->len) + 1u);
        value(fromPtr(TAG_OBJ, buf));
    }

    void object(JSVal v) {
        JSObject* o = asPtr<JSObject>(v);
        const DomBridge* br = get_bridge(&rt);
        if (br && (o == br->doc_obj || br->bound_objects.count(o))) throw_clone_error(rt, "A node could not be cloned.");
        if (o->flags & OBJ_PROXY) throw_clone_error(rt, "A proxy or window could not be cloned.");
        if (o->flags & OBJ_NATIVE) {
            if (native(o)) return;
        } else if (o->proto && o->proto != rt.objProto) {
            if (host(v)) return;
            o = asPtr<JSObject>(v);
            if (isErrorProtoChain(&rt, o)) return error(v);
        }
        tag(CloneTag::Object);
        open(v, CloneTag::Object);
        _stack.back().keys = rt.objAllOwnKeys(o, true, false);
    }

    // False: an ordinary object after all
    bool native(JSObject* o) {
        switch (static_cast<NativeKind>(o->nativeKind)) {
        case NK_ARGS: return false;
        case NK_DATE:
            tag(CloneTag::Date);
            dbl(static_cast<const JSDate*>(o->nativeData)->ms);
            return true;
        case NK_REGEXP: {
            const auto* re = static_cast<const JSRegExp*>(o->nativeData);
            tag(CloneTag::RegExp);
            str(re->patStr());
            str(re->flagsStr());
            return true;
        }
        case NK_PRIM_BOX: {
            const JSVal boxed = static_cast<const JSPrimBox*>(o->nativeData)->val;
            tag(CloneTag::Boxed);
            if (!primitive(boxed)) throw_clone_error(rt, "A symbol could not be cloned.");
            return true;
        }
        case NK_ARRAYBUFFER: {
            const auto* ab = static_cast<const JSArrayBuffer*>(o->nativeData);
            if (ab->detached) throw_clone_error(rt, "An ArrayBuffer is detached and could not be cloned.");
            if (ab->shared) throw_clone_error(rt, "A SharedArrayBuffer could not be cloned.");
            tag(CloneTag::Buffer);
            num(ab->byteLen);
            num(ab->resizable ? static_cast<uint64_t>(ab->maxByteLen) + 1u : 0u);
            raw(ab->data, ab->byteLen);
            return true;
        }
        case NK_DATAVIEW: {
            const auto* dv = static_cast<const JSDataView*>(o->nativeData);
            if (dv->oob) throw_clone_error(rt, "An ArrayBuffer is detached or too short and could not be cloned.");
            tag(CloneTag::View);
            num(dv->byteOffset);
            num(dv->tracks ? 0u : static_cast<uint64_t>(dv->byteLen) + 1u);
            value(fromPtr(TAG_OBJ, dv->bufferObj));
            return true;
        }
        case NK_MAP: {
            const auto* m = static_cast<const JSMap*>(o->nativeData);
            tag(CloneTag::Map);
            open(fromPtr(TAG_OBJ, o), CloneTag::Map);
            for (u32 i = 0; i < m->entLen; ++i) {
                if (!m->alive[i]) continue;
                item(m->entries[i].first);
                item(m->entries[i].second);
            }
            return true;
        }
        case NK_SET: {
            const auto* s = static_cast<const JSSet*>(o->nativeData);
            tag(CloneTag::Set);
            open(fromPtr(TAG_OBJ, o), CloneTag::Set);
            for (u32 i = 0; i < s->entLen; ++i)
                if (s->alive[i]) item(s->entries[i]);
            return true;
        }
        case NK_EVENT_TARGET: // a port that is transferred
            if (host(fromPtr(TAG_OBJ, o))) return true;
            [[fallthrough]];
        default: throw_clone_error(rt, "The object could not be cloned.");
        }
    }

    void item(JSVal v) {
        _roots.push(v);
        _stack.back().items.push_back(v);
    }

    // The classes of the prelude know their state themselves
    bool host(JSVal v) {
        if (!isTag(_host, TAG_FUNC)) return false;
        const JSVal state = rt.call(_host, JS_UNDEF, &v, 1);
        if (!isTag(state, TAG_ARR)) return false;
        _roots.push(state);
        JSArray* a = asPtr<JSArray>(state);
        if (a->len == 1) {
            tag(CloneTag::Port);
            num(static_cast<uint64_t>(toNumber(rt.arrGetAt(a, 0))));
            return true;
        }
        const JSVal name = rt.arrGetAt(a, 0);
        tag(CloneTag::Host);
        str(isTag(name, TAG_STR) ? strView(asPtr<JSString>(name)) : std::string_view());
        value(rt.arrGetAt(a, 1));
        return true;
    }

    void own_string(JSVal v, u32 pid) {
        const JSVal s = rt.getProp(v, pid);
        if (s == JS_UNDEF) {
            num(0);
            return;
        }
        _roots.push(s);
        const std::string_view sv = isTag(s, TAG_STR) ? strView(asPtr<JSString>(s)) : std::string_view(_text = rt.toString(s));
        _roots.push(fromPtr(TAG_STR, rt.newString(sv)));
        num(1);
        str(strView(asPtr<JSString>(_roots.vals.back())));
    }

    void error(JSVal v) {
        tag(CloneTag::Error);
        own_string(v, rt.propName);
        own_string(v, rt.propMessage);
        own_string(v, rt.internProp("stack"));
    }

    void step() {
        Level& l = _stack.back();
        if (l.kind == CloneTag::Map || l.kind == CloneTag::Set) {
            if (l.next < l.items.size()) return value(l.items[l.next++]); // may move the levels
        } else if (l.kind == CloneTag::Array) {
            JSArray* a = asPtr<JSArray>(l.obj);
            if (l.items.empty()) {
                if (l.next < l.len) {
                    const u32 i = static_cast<u32>(l.next++);
                    tag(CloneTag::Key);
                    num(i);
                    return value(rt.arrGetAt(a, i));
                }
            } else if (l.items[l.next] != JS_UNDEF) {
                const JSVal key = l.items[l.next++], arr = l.obj;
                const u32 pid = rt.internProp(strView(asPtr<JSString>(key)));
                return property(arr, pid);
            }
        } else if (l.next < l.keys.size()) {
            const u32 pid = l.keys[l.next++];
            JSObject* o = asPtr<JSObject>(l.obj);
            if (!rt.objHasOwnAny(o, pid) || !rt.isPropEnumerable(o, pid)) return;
            return property(l.obj, pid);
        }
        tag(CloneTag::End);
        _stack.pop_back();
    }

    void property(JSVal obj, u32 pid) {
        const JSVal v = rt.getProp(obj, pid);
        _roots.push(v);
        tag(CloneTag::Key);
        if (isTag(obj, TAG_ARR)) {
            u32 index = 0;
            const bool is_index = rt.isArrayIndexPid(pid, index);
            num(is_index ? index : UINT32_MAX);
            if (is_index) return value(v);
        }
        str(rt.propNames[pid]);
        value(v);
    }
};

// The other half: `host` gets a name and a state, or the number of a port, and returns the object. No other script runs.
class CloneReader {
public:
    CloneReader(JSRuntime& r, JSVal host, std::string_view in) : rt(r), _host(host), _roots(r), _in(in) {
        _roots.push(JS_UNDEF); // the result, later the value that was read last
    }

    JSVal run() {
        read();
        while (!_stack.empty()) step();
        return _result == SIZE_MAX ? _roots.vals[0] : _roots.vals[_result];
    }

private:
    struct Level {
        CloneTag kind = CloneTag::Object;
        size_t slot = 0;     // of the object in _roots, for a Host of its state
        size_t key_slot = 0; // Map
        bool dense = false, has_key = false;
        u32 key = 0;         // property id; index of an Array
        bool index = false;
        size_t number = 0;   // Host
        std::string name;
    };

    JSRuntime& rt;
    JSVal _host;
    CloneRoots _roots;
    std::string_view _in;
    size_t _at = 0;
    std::vector<size_t> _numbered; // slots in _roots by the number of the object
    std::vector<Level> _stack;
    size_t _result = SIZE_MAX;

    void need(size_t n) {
        if (_in.size() - _at < n) throw_clone_error(rt, "The message is damaged.");
    }
    CloneTag tag() {
        need(1);
        return static_cast<CloneTag>(_in[_at++]);
    }
    uint64_t num() {
        uint64_t n = 0;
        for (unsigned shift = 0;; shift += 7) {
            need(1);
            const auto c = static_cast<uint8_t>(_in[_at++]);
            if (shift < 64) n |= static_cast<uint64_t>(c & 0x7F) << shift;
            if (!(c & 0x80)) return n;
        }
    }
    std::string_view raw(uint64_t n) {
        need(n);
        const std::string_view s = _in.substr(_at, n);
        _at += n;
        return s;
    }
    std::string_view str() { return raw(num()); }
    double dbl() {
        double d;
        std::memcpy(&d, raw(sizeof d).data(), sizeof d);
        return d;
    }
    JSVal string() { return fromPtr(TAG_STR, rt.newString(str())); }

    size_t hold(JSVal v) {
        _roots.push(v);
        return _roots.vals.size() - 1;
    }
    JSVal object(JSObject* o) {
        _numbered.push_back(hold(fromPtr(TAG_OBJ, o)));
        return _roots.vals.back();
    }

    bool primitive(CloneTag t, JSVal& v) {
        switch (t) {
        case CloneTag::Undefined: v = JS_UNDEF; return true;
        case CloneTag::Null: v = JS_NULL; return true;
        case CloneTag::True: v = JS_TRUE; return true;
        case CloneTag::False: v = JS_FALSE; return true;
        case CloneTag::Number: v = fromNum(dbl()); return true;
        case CloneTag::String: v = string(); return true;
        case CloneTag::BigInt: {
            const bool neg = num() != 0;
            const uint64_t n = num();
            _big.neg = neg;
            _big.d.resize(n);
            if (n) std::memcpy(_big.d.data(), raw(n * sizeof(uint32_t)).data(), n * sizeof(uint32_t));
            v = rt.newBigInt(_big);
            return true;
        }
        default: return false;
        }
    }
    VmBigInt _big;

    void open(CloneTag kind, JSVal v, bool dense = false) {
        _numbered.push_back(hold(v));
        Level l;
        l.kind = kind;
        l.slot = _numbered.back();
        l.dense = dense;
        if (kind == CloneTag::Map) l.key_slot = hold(JS_UNDEF);
        if (_stack.empty()) _result = l.slot;
        else if (_stack.back().kind == CloneTag::Host) _stack.back().slot = l.slot; // built when its state is complete
        else store(v);
        _stack.push_back(std::move(l));
    }

    // A value without open parts
    void leaf(JSVal v) {
        _roots.vals[0] = v;
        if (_stack.empty()) return;
        if (_stack.back().kind != CloneTag::Host) return store(v);
        _stack.back().slot = hold(v);
        build();
    }

    void build() {
        const size_t number = _stack.back().number;
        JSVal args[2] = {fromPtr(TAG_STR, rt.newString(_stack.back().name)), _roots.vals[_stack.back().slot]};
        GcFrame gf{rt.gcTop, args, 2};
        rt.gcTop = &gf;
        const JSVal v = rt.call(_host, JS_UNDEF, args, 2);
        rt.gcTop = gf.prev;
        _numbered[number] = hold(v);
        _stack.pop_back();
        leaf(v);
    }

    void store(JSVal v) {
        Level& l = _stack.back();
        const JSVal obj = _roots.vals[l.slot];
        switch (l.kind) {
        case CloneTag::Map:
            if (!l.has_key) _roots.vals[l.key_slot] = v;
            else {
                asNativeVal<JSMap, NK_MAP>(obj)->set(_roots.vals[l.key_slot], v);
                JSRuntime::wbObj(asPtr<JSObject>(obj));
            }
            l.has_key = !l.has_key;
            break;
        case CloneTag::Set:
            asNativeVal<JSSet, NK_SET>(obj)->add(v);
            JSRuntime::wbObj(asPtr<JSObject>(obj));
            break;
        case CloneTag::Array:
            if (l.dense) {
                rt.arrSetAt(asPtr<JSArray>(obj), l.key, v);
                break;
            }
            [[fallthrough]];
        default: js_def_accessor(&rt, obj, l.index ? rt.internProp(std::to_string(l.key)) : l.key, v, 3);
        }
    }

    struct View {
        uint64_t off = 0, count = 0;
        bool tracks = false; // its length follows the buffer
        // Of elements of `size` bytes, 0 when it follows the buffer
        u32 length(CloneReader& r, JSObject* buf, u32 size) const {
            const auto* ab = asNative<JSArrayBuffer, NK_ARRAYBUFFER>(buf);
            if (off > ab->byteLen || count > (ab->byteLen - off) / size || (tracks && !ab->resizable)) throw_clone_error(r.rt, "The message is damaged.");
            return static_cast<u32>(count);
        }
    };
    View view() {
        const uint64_t off = num(), count = num(); // the writer adds 1
        return {off, count ? count - 1 : 0, !count};
    }
    JSObject* buffer() {
        if (tag() == CloneTag::Ref) {
            const uint64_t n = num();
            if (n < _numbered.size() && asNativeVal<JSArrayBuffer, NK_ARRAYBUFFER>(_roots.vals[_numbered[n]]))
                return asPtr<JSObject>(_roots.vals[_numbered[n]]);
            throw_clone_error(rt, "The message is damaged.");
        }
        return new_buffer();
    }
    JSObject* new_buffer() {
        const uint64_t len = num(), max = num();
        const std::string_view bytes = raw(len);
        JSObject* o = rt.newArrayBuffer(static_cast<u32>(len), false, max != 0, max ? static_cast<u32>(max - 1) : 0u);
        auto* ab = asNative<JSArrayBuffer, NK_ARRAYBUFFER>(o);
        if (!ab->data) rt.throwRangeError("Array buffer allocation failed");
        if (len) std::memcpy(ab->data, bytes.data(), len);
        object(o);
        return o;
    }

    // Reads one value, or opens the object that the next steps fill
    void read() {
        const CloneTag t = tag();
        JSVal v = JS_UNDEF;
        if (primitive(t, v)) return leaf(v);
        switch (t) {
        case CloneTag::Ref: {
            const uint64_t n = num();
            if (n >= _numbered.size()) throw_clone_error(rt, "The message is damaged.");
            return leaf(_roots.vals[_numbered[n]]);
        }
        case CloneTag::Boxed:
            if (!primitive(tag(), v)) throw_clone_error(rt, "The message is damaged.");
            hold(v);
            return leaf(object(asPtr<JSObject>(rt.boxPrimitive(v))));
        case CloneTag::Date: {
            JSObject* o = rt.newObject(0, rt.dateProto);
            attachNative<JSDate, NK_DATE>(o, JSDate{dbl()});
            return leaf(object(o));
        }
        case CloneTag::RegExp:
            _pattern = str();
            _flags = str();
            return leaf(object(asPtr<JSObject>(makeRegExpObj(&rt, _pattern, _flags))));
        case CloneTag::Buffer: return leaf(fromPtr(TAG_OBJ, new_buffer()));
        case CloneTag::Typed: {
            const auto kind = static_cast<u32>(num());
            const View at = view();
            const size_t number = _numbered.size();
            _numbered.push_back(0);
            JSObject* buf = buffer();
            const u32 len = at.length(*this, buf, taElemSize(kind));
            v = fromPtr(TAG_TYPED, rt.newTypedFromBuffer(kind, buf, static_cast<u32>(at.off), len, at.tracks));
            _numbered[number] = hold(v);
            return leaf(v);
        }
        case CloneTag::View: {
            const View at = view();
            const size_t number = _numbered.size();
            _numbered.push_back(0);
            JSObject* buf = buffer();
            const u32 len = at.length(*this, buf, 1);
            JSObject* o = rt.newDataView(buf, static_cast<u32>(at.off), len, at.tracks);
            _numbered[number] = hold(fromPtr(TAG_OBJ, o));
            return leaf(fromPtr(TAG_OBJ, o));
        }
        case CloneTag::Map: {
            JSObject* o = rt.newObject(0, rt.mapProto);
            attachNative<JSMap, NK_MAP>(o);
            return open(t, fromPtr(TAG_OBJ, o));
        }
        case CloneTag::Set: {
            JSObject* o = rt.newObject(0, rt.setProto);
            attachNative<JSSet, NK_SET>(o);
            return open(t, fromPtr(TAG_OBJ, o));
        }
        case CloneTag::Array: {
            const auto len = static_cast<u32>(num());
            const bool dense = num() != 0;
            JSArray* a = rt.newArray(dense ? len : 0u);
            open(t, fromPtr(TAG_ARR, a), dense);
            if (!dense) rt.setProp(_roots.vals[_stack.back().slot], rt.propLength, fromNum(len));
            return;
        }
        case CloneTag::Object: return open(t, fromPtr(TAG_OBJ, rt.newObject(0, rt.objProto)));
        case CloneTag::Error: return leaf(error());
        case CloneTag::Host: {
            Level l;
            l.kind = t;
            l.name = str();
            l.number = _numbered.size();
            _numbered.push_back(0);
            _stack.push_back(std::move(l));
            return;
        }
        case CloneTag::Port: {
            const JSVal n = fromNum(static_cast<double>(num()));
            const size_t number = _numbered.size();
            _numbered.push_back(0);
            v = rt.call(_host, JS_UNDEF, &n, 1);
            _numbered[number] = hold(v);
            return leaf(v);
        }
        default: throw_clone_error(rt, "The message is damaged.");
        }
    }
    std::string _pattern, _flags;

    JSVal error() {
        std::string_view part[3];
        bool has[3];
        for (int i = 0; i < 3; ++i)
            if ((has[i] = num() != 0)) part[i] = str();
        const char* name = "Error";
        for (const char* n : {"EvalError", "RangeError", "ReferenceError", "SyntaxError", "TypeError", "URIError"})
            if (part[0] == n) name = n;
        const JSVal v = object(asPtr<JSObject>(rt.newErrorObj(name, part[1])));
        if (has[2]) rt.setObjProp(asPtr<JSObject>(v), rt.internProp("stack"), fromPtr(TAG_STR, rt.newString(part[2])));
        return v;
    }

    void step() {
        Level& l = _stack.back();
        if (l.kind == CloneTag::Host) return read(); // its state
        if (l.kind == CloneTag::Object || l.kind == CloneTag::Array) {
            if (tag() == CloneTag::Key) {
                l.index = false;
                if (l.kind == CloneTag::Array) {
                    const uint64_t i = num();
                    l.index = i != UINT32_MAX;
                    l.key = static_cast<u32>(i);
                    if (l.dense && i >= asPtr<JSArray>(_roots.vals[l.slot])->len) throw_clone_error(rt, "The message is damaged.");
                }
                if (!l.index) l.key = rt.internProp(str());
                return read();
            }
        } else {
            need(1);
            if (static_cast<CloneTag>(_in[_at]) != CloneTag::End) return read();
            ++_at;
        }
        _stack.pop_back();
        if (!_stack.empty() && _stack.back().kind == CloneTag::Host) build();
    }
};

// Both return false when a script or the value threw; the error is in rt.thrownVal
[[gnu::noinline]] bool clone_write(JSRuntime& rt, JSVal v, JSVal host, std::string& out) {
    CloneWriter w(rt, host, out);
    ErrFrame ef;
    rt.pushErrFrame(ef);
    if (setjmp(ef.env) == 0) {
        w.run(v);
        rt.errTop = ef.prev;
        return true;
    }
    rt.errTop = ef.prev;
    return false;
}

[[gnu::noinline]] bool clone_read(JSRuntime& rt, std::string_view bytes, JSVal host, JSVal& out) {
    CloneReader r(rt, host, bytes);
    ErrFrame ef;
    rt.pushErrFrame(ef);
    if (setjmp(ef.env) == 0) {
        out = r.run();
        rt.errTop = ef.prev;
        return true;
    }
    rt.errTop = ef.prev;
    return false;
}
