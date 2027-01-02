// brwsr - content attributes as properties of the element interfaces (HTML 2.6.1)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

// Included by js_engine.cc: one table by interface, one loop that makes the accessors.
// Not in the table are attributes whose function is missing, so that pages keep their own replacement:
// inert, command, commandForElement, closedBy, blocking, headingOffset, headingReset, shadowRoot..., autocapitalize,
// autocorrect, writingSuggestions, Input alpha and colorSpace, Image controls, Media loading, <marquee> and <frame>.

enum class Reflect : uint8_t {
    String, NullIsEmpty, Nullable, Bool, Url, DocumentUrl, Words, Tokens,
    Long, NonNegative, ULong, Positive, PositiveOr, Range, Double, PositiveDouble,
};

// An attribute that is limited to known values, and its state when it is missing (nullptr: null), unknown or empty
struct ReflectWords {
    const char* words;
    const char* missing = "";
    const char* invalid = "";
    const char* empty = nullptr;
};

struct ReflectRow {
    const char* on;    // interfaces, without HTML and Element
    const char* names; // properties, name:attribute if the attribute is not the name in lower case
    Reflect kind = Reflect::String;
    double def = 0, min = 0, max = 0;
    const ReflectWords* words = nullptr;
};

constexpr ReflectWords kCors{"anonymous use-credentials", nullptr, "anonymous"};
constexpr ReflectWords kReferrer{"no-referrer no-referrer-when-downgrade same-origin origin strict-origin origin-when-cross-origin strict-origin-when-cross-origin unsafe-url"};
constexpr ReflectWords kLoading{"lazy eager", "eager", "eager"};
constexpr ReflectWords kDecoding{"async sync auto", "auto", "auto"};
constexpr ReflectWords kPriority{"high low auto", "auto", "auto"};
constexpr ReflectWords kPreload{"none metadata auto", "metadata", "metadata", "auto"};
constexpr ReflectWords kLinkAs{"fetch audio document embed font image json manifest object report script sharedworker style track video worker xslt"};
constexpr ReflectWords kScope{"row col rowgroup colgroup"};
constexpr ReflectWords kTrackKind{"subtitles captions descriptions chapters metadata", "subtitles", "metadata"};
constexpr ReflectWords kDir{"ltr rtl auto"};
constexpr ReflectWords kEnterKey{"enter done go next previous search send"};
constexpr ReflectWords kInputMode{"none text tel url email numeric decimal search"};
constexpr ReflectWords kInputType{"hidden text search tel url email password date month week time datetime-local number range color checkbox radio file submit image reset button", "text", "text"};
constexpr ReflectWords kButtonType{"submit reset button", "submit", "submit"};
constexpr ReflectWords kMethod{"get post dialog", "get", "get"};
constexpr ReflectWords kFormMethod{"get post dialog", "", "get"};
constexpr ReflectWords kEnctype{"application/x-www-form-urlencoded multipart/form-data text/plain", "application/x-www-form-urlencoded", "application/x-www-form-urlencoded"};
constexpr ReflectWords kFormEnctype{"application/x-www-form-urlencoded multipart/form-data text/plain", "", "application/x-www-form-urlencoded"};
constexpr ReflectWords kOnOff{"on off", "on", "on"};
constexpr ReflectWords kPopoverAction{"toggle show hide", "toggle", "toggle"};

constexpr ReflectRow kReflect[] = {
    // Element (DOM, WAI-ARIA)
    {"Element", "slot"},
    {"Element", "part", Reflect::Tokens},
    {"Element", "role ariaAtomic:aria-atomic ariaAutoComplete:aria-autocomplete ariaBrailleLabel:aria-braillelabel "
        "ariaBrailleRoleDescription:aria-brailleroledescription ariaBusy:aria-busy ariaChecked:aria-checked ariaColCount:aria-colcount "
        "ariaColIndex:aria-colindex ariaColIndexText:aria-colindextext ariaColSpan:aria-colspan ariaCurrent:aria-current "
        "ariaDescription:aria-description ariaDisabled:aria-disabled ariaExpanded:aria-expanded ariaHasPopup:aria-haspopup ariaHidden:aria-hidden "
        "ariaInvalid:aria-invalid ariaKeyShortcuts:aria-keyshortcuts ariaLabel:aria-label ariaLevel:aria-level ariaLive:aria-live "
        "ariaModal:aria-modal ariaMultiLine:aria-multiline ariaMultiSelectable:aria-multiselectable ariaOrientation:aria-orientation "
        "ariaPlaceholder:aria-placeholder ariaPosInSet:aria-posinset ariaPressed:aria-pressed ariaReadOnly:aria-readonly "
        "ariaRelevant:aria-relevant ariaRequired:aria-required ariaRoleDescription:aria-roledescription ariaRowCount:aria-rowcount "
        "ariaRowIndex:aria-rowindex ariaRowIndexText:aria-rowindextext ariaRowSpan:aria-rowspan ariaSelected:aria-selected "
        "ariaSetSize:aria-setsize ariaSort:aria-sort ariaValueMax:aria-valuemax ariaValueMin:aria-valuemin ariaValueNow:aria-valuenow "
        "ariaValueText:aria-valuetext", Reflect::Nullable},
    // Every HTML element
    {"HTML", "title lang accessKey"},
    {"HTML", "dir", Reflect::Words, 0, 0, 0, &kDir},
    {"HTML", "enterKeyHint", Reflect::Words, 0, 0, 0, &kEnterKey},
    {"HTML", "inputMode", Reflect::Words, 0, 0, 0, &kInputMode},
    {"HTML SVG MathML", "autofocus", Reflect::Bool},
    // Strings
    {"Meta IFrame Object Map Form Input Button Select TextArea Output FieldSet Details Slot Anchor Embed Image Param", "name"},
    {"Link OList Source Embed Object Script LI Param Style UList Anchor Area", "type"},
    {"Base Anchor Area Form Link", "target"},
    {"Link Anchor Area Form", "rel"},
    {"Link Meta Style Source", "media"},
    {"Link Script", "integrity"},
    {"Link", "imageSizes imageSrcset"},
    {"Meta", "httpEquiv:http-equiv content scheme"},
    {"Link Anchor Area", "hreflang"},
    {"Anchor Area", "download ping coords shape"},
    {"Data Button Param", "value"},
    {"Time Mod", "dateTime"},
    {"Source Image", "sizes srcset"},
    {"Image Area Input", "alt"},
    {"Image Input Object", "useMap"},
    {"IFrame", "allow srcdoc"},
    {"IFrame Embed Object TableCol HR Table TableCell", "width"},
    {"IFrame Embed Object TableCell", "height"},
    {"Track", "srclang"},
    {"Track OptGroup", "label"},
    {"TableCell", "headers abbr axis"},
    {"Form", "acceptCharset:accept-charset"},
    {"Label Script", "htmlFor:for"},
    {"Input", "accept max min pattern step defaultValue:value"},
    {"Input Select TextArea", "autocomplete"},
    {"Input TextArea", "dirName placeholder"},
    {"Input Button", "formTarget"},
    {"TextArea", "wrap"},
    {"FrameSet", "cols rows"},
    {"IFrame", "scrolling frameBorder"},
    {"Anchor Link Script", "charset"},
    {"Anchor Link", "rev"},
    {"Body", "background"},
    {"BR", "clear"},
    {"TableCaption TableCol Div Embed Heading HR IFrame Image Input Legend Object Paragraph Table TableSection TableCell TableRow", "align"},
    {"TableCol TableSection TableCell TableRow", "ch:char chOff:charoff vAlign"},
    {"Font", "face"},
    {"Font HR", "size"},
    {"HR", "color"},
    {"Html", "version"},
    {"Object", "archive code standby codeType"},
    {"Param", "valueType"},
    {"Script", "event"},
    {"Table", "border frame rules summary"},
    {"IFrame", "marginHeight marginWidth", Reflect::NullIsEmpty},
    {"Body", "text link vLink aLink", Reflect::NullIsEmpty},
    {"Body Table TableCell TableRow", "bgColor", Reflect::NullIsEmpty},
    {"Font", "color", Reflect::NullIsEmpty},
    {"Image Object", "border", Reflect::NullIsEmpty},
    {"Table", "cellPadding cellSpacing", Reflect::NullIsEmpty},
    // Booleans
    {"Link Input Button Select OptGroup Option TextArea FieldSet", "disabled", Reflect::Bool},
    {"OList", "reversed", Reflect::Bool},
    {"Image", "isMap", Reflect::Bool},
    {"Media", "controls autoplay defaultMuted:muted", Reflect::Bool},
    {"IFrame", "allowFullscreen", Reflect::Bool},
    {"Video", "playsInline", Reflect::Bool},
    {"Track", "default", Reflect::Bool},
    {"Form", "noValidate", Reflect::Bool},
    {"Input", "defaultChecked:checked", Reflect::Bool},
    {"Input Button", "formNoValidate", Reflect::Bool},
    {"Input Select", "multiple", Reflect::Bool},
    {"Input TextArea", "readOnly", Reflect::Bool},
    {"Input Select TextArea", "required", Reflect::Bool},
    {"Option", "defaultSelected:selected", Reflect::Bool},
    {"Details", "open", Reflect::Bool},
    {"Script", "noModule defer", Reflect::Bool},
    {"Area", "noHref", Reflect::Bool},
    {"Directory DList Menu OList UList", "compact", Reflect::Bool},
    {"HR", "noShade", Reflect::Bool},
    {"Object", "declare", Reflect::Bool},
    {"TableCell", "noWrap", Reflect::Bool},
    // URLs
    {"Anchor Area Base Link", "href", Reflect::Url},
    {"Quote Mod", "cite", Reflect::Url},
    {"Source IFrame Embed Track Input Script", "src", Reflect::Url},
    {"Object", "data codeBase", Reflect::Url},
    {"Video", "poster", Reflect::Url},
    {"IFrame Image", "longDesc", Reflect::Url},
    {"Image", "lowsrc", Reflect::Url},
    {"Form", "action", Reflect::DocumentUrl},
    {"Input Button", "formAction", Reflect::DocumentUrl},
    // Token lists
    {"Link Anchor Area Form", "relList:rel", Reflect::Tokens},
    {"Link", "sizes", Reflect::Tokens},
    {"Output", "htmlFor:for", Reflect::Tokens},
    // Numbers
    {"OList", "start", Reflect::Long, 1},
    {"LI", "value", Reflect::Long},
    {"Pre", "width", Reflect::Long},
    {"Input TextArea", "maxLength minLength", Reflect::NonNegative, -1},
    {"Source Video", "width height", Reflect::ULong},
    {"Image Object", "hspace vspace", Reflect::ULong},
    {"Select", "size", Reflect::ULong},
    {"Input", "size", Reflect::Positive, 20},
    {"TextArea", "cols", Reflect::PositiveOr, 20},
    {"TextArea", "rows", Reflect::PositiveOr, 2},
    {"TableCol", "span", Reflect::Range, 1, 1, 1000},
    {"TableCell", "colSpan", Reflect::Range, 1, 1, 1000},
    {"TableCell", "rowSpan", Reflect::Range, 1, 0, 65534},
    {"Progress", "max", Reflect::PositiveDouble, 1},
    // Known values only
    {"Link Script Image Media", "crossOrigin", Reflect::Words, 0, 0, 0, &kCors},
    {"Anchor Area Link Script IFrame Image", "referrerPolicy", Reflect::Words, 0, 0, 0, &kReferrer},
    {"Image IFrame", "loading", Reflect::Words, 0, 0, 0, &kLoading},
    {"Image", "decoding", Reflect::Words, 0, 0, 0, &kDecoding},
    {"Image Link Script", "fetchPriority", Reflect::Words, 0, 0, 0, &kPriority},
    {"Media", "preload", Reflect::Words, 0, 0, 0, &kPreload},
    {"Link", "as", Reflect::Words, 0, 0, 0, &kLinkAs},
    {"TableCell", "scope", Reflect::Words, 0, 0, 0, &kScope},
    {"Track", "kind", Reflect::Words, 0, 0, 0, &kTrackKind},
    {"Input", "type", Reflect::Words, 0, 0, 0, &kInputType},
    {"Button", "type", Reflect::Words, 0, 0, 0, &kButtonType},
    {"Form", "method", Reflect::Words, 0, 0, 0, &kMethod},
    {"Form", "enctype encoding:enctype", Reflect::Words, 0, 0, 0, &kEnctype},
    {"Form", "autocomplete", Reflect::Words, 0, 0, 0, &kOnOff},
    {"Input Button", "formMethod", Reflect::Words, 0, 0, 0, &kFormMethod},
    {"Input Button", "formEnctype", Reflect::Words, 0, 0, 0, &kFormEnctype},
    {"Input Button", "popoverTargetAction", Reflect::Words, 0, 0, 0, &kPopoverAction},
};

constexpr size_t reflected_count() {
    size_t n = 0;
    for (const ReflectRow& row : kReflect) {
        ++n;
        for (const char* p = row.names; *p; ++p) n += *p == ' ';
    }
    return n;
}

struct Reflected {
    const ReflectRow* row;
    std::string name, attr;
};

const std::vector<Reflected>& reflected_attributes() {
    static const std::vector<Reflected> all = [] {
        std::vector<Reflected> out;
        out.reserve(reflected_count());
        for (const ReflectRow& row : kReflect)
            for (const std::string_view item : split_ws(row.names)) {
                const size_t colon = item.find(':');
                std::string name(item.substr(0, colon)), attr = colon == item.npos ? ascii_lower(name) : std::string(item.substr(colon + 1));
                out.push_back({&row, std::move(name), std::move(attr)});
            }
        return out;
    }();
    return all;
}

// "Rules for parsing integers" (HTML 2.3.4.1), as a double that holds any run of digits
bool parse_html_integer(std::string_view s, double& out) {
    size_t i = 0;
    while (i < s.size() && is_ascii_space(s[i])) ++i;
    const bool minus = i < s.size() && s[i] == '-';
    if (i < s.size() && (s[i] == '-' || s[i] == '+')) ++i;
    if (i >= s.size() || s[i] < '0' || s[i] > '9') return false;
    double v = 0;
    for (; i < s.size() && s[i] >= '0' && s[i] <= '9'; ++i) v = v * 10 + (s[i] - '0');
    out = minus && v != 0 ? -v : v;
    return true;
}

double reflected_number(const ReflectRow& row, std::string_view text) {
    constexpr double kMaxLong = 2147483647;
    if (row.kind == Reflect::Double || row.kind == Reflect::PositiveDouble) {
        float v = 0;
        return parse_float(text, v) && std::isfinite(v) && (row.kind == Reflect::Double || v > 0) ? static_cast<double>(v) : row.def;
    }
    double v = 0;
    if (!parse_html_integer(text, v)) return row.def;
    if (row.kind == Reflect::Long) return v >= -kMaxLong - 1 && v <= kMaxLong ? v : row.def;
    if (row.kind == Reflect::Range) return v < 0 ? row.def : std::clamp(v, row.min, row.max);
    const double least = row.kind == Reflect::Positive || row.kind == Reflect::PositiveOr ? 1 : 0;
    return v >= least && v <= kMaxLong ? v : row.def;
}

// Address of the document that an element is in
Url address_of_document(DomBridge* br, const Node* n) {
    const Document* doc = n->owner_doc;
    if (doc && doc != br->doc && doc->root)
        if (Url own = Url::parse(document_url(br, doc->root->id)); own.valid && own.scheme != "about") return own;
    return Url::parse(br->url);
}

// The base URL of its document; that of a <base> itself is the one without it
Url base_of_document(DomBridge* br, const Node* n) {
    const Document* doc = n->owner_doc ? n->owner_doc : br->doc;
    const Node* own = doc && doc->root ? doc->base_element() : nullptr;
    Url base;
    const bool shown = doc == br->doc || (doc && doc->root && br->iframe_root_to_el.count(doc->root->id));
    if (shown && !br->worker && br->document_base && *br->document_base) base = (*br->document_base)(*n, own != n);
    if (base.valid) return base;
    base = address_of_document(br, n);
    if (own && own != n)
        if (Url resolved = Url::resolve(base, own->attr("href")); resolved.valid) return resolved;
    return base;
}

std::string reflected_url(DomBridge* br, const Node* n, std::string_view raw) {
    // blob:, mailto: and others that Url does not take apart
    const std::string_view text = trim_view(raw);
    const size_t colon = text.find(':');
    if (colon != text.npos && colon > 0 && is_ascii_alpha(text[0]) && !Url::parse(text).valid &&
        std::all_of(text.begin(), text.begin() + static_cast<std::ptrdiff_t>(colon), [](char c) { return is_ascii_alpha(c) || is_ascii_digit(c) || c == '+' || c == '-' || c == '.'; }))
        return std::string(text);
    const Url url = Url::resolve(base_of_document(br, n), text);
    return url.valid ? url.str() : std::string(raw);
}

const char* reflected_word(const ReflectWords& words, std::string_view value, std::string& canonical) {
    if (value.empty()) return words.empty ? words.empty : words.invalid;
    for (const std::string_view word : split_ws(words.words))
        if (ascii_ieq(word, value)) return (canonical = word).c_str();
    return words.invalid;
}

// Each attribute keeps its list, the same object at every read
JSVal reflected_tokens(JSRuntime* r, DomBridge* br, JSObject* wrapper, uint32_t node, size_t index) {
    if (br->token_list_pids.empty()) br->token_list_pids.resize(reflected_attributes().size(), UINT32_MAX);
    u32& pid = br->token_list_pids[index];
    if (pid == UINT32_MAX) pid = r->newPrivateId("tokens", JSRuntime::PRIV_FIELD);
    JSVal roots[2] = {fromPtr(TAG_OBJ, wrapper), r->getObjProp(wrapper, pid)};
    if (roots[1] != JS_UNDEF) return roots[1];
    GcFrame gf{r->gcTop, roots, 2};
    r->gcTop = &gf;
    roots[1] = make_token_list(br, node, reflected_attributes()[index].attr.c_str());
    r->setObjProp(wrapper, br->token_list_pids[index], roots[1]);
    r->gcTop = gf.prev;
    return roots[1];
}

// An accessor works for the elements of its interfaces only
Node* reflecting_element(JSRuntime* r, DomBridge* br, JSVal th, size_t index) {
    Node* n = br ? unwrap_node(r, th) : nullptr;
    if (is_real_element(n)) {
        const auto& protos = br->reflect_protos[index];
        for (const JSObject* p = interface_of(br, n); p; p = p->proto)
            if (std::find(protos.begin(), protos.end(), p) != protos.end()) return n;
    }
    r->throwTypeError("Illegal invocation");
    return nullptr;
}

JSVal reflect_get(JSRuntime* r, JSVal th, size_t index) {
    DomBridge* br = get_bridge(r);
    const Node* n = reflecting_element(r, br, th, index);
    const Reflected& a = reflected_attributes()[index];
    const ReflectRow& row = *a.row;
    const auto text = [&](std::string_view s) { return s.empty() ? fromPtr(TAG_STR, r->emptyStr) : fromPtr(TAG_STR, r->newString(s)); };
    if (row.kind == Reflect::Tokens) return reflected_tokens(r, br, asPtr<JSObject>(th), n->id, index);
    const bool has = n->has_attr(a.attr);
    const std::string_view value = n->attr(a.attr);
    switch (row.kind) {
    case Reflect::Bool: return has ? JS_TRUE : JS_FALSE;
    case Reflect::Nullable: return has ? text(value) : JS_NULL;
    case Reflect::Url: return has ? text(reflected_url(br, n, value)) : text("");
    case Reflect::DocumentUrl: return text(value.empty() ? address_of_document(br, n).str() : reflected_url(br, n, value));
    case Reflect::Words: {
        std::string canonical;
        const char* word = has ? reflected_word(*row.words, value, canonical) : row.words->missing;
        return word ? text(word) : JS_NULL;
    }
    case Reflect::String: case Reflect::NullIsEmpty: case Reflect::Tokens: return text(value);
    default: return fromNum(has ? reflected_number(row, value) : row.def);
    }
}

void reflect_write(DomBridge* br, const NodeRef& ref, const Reflected& a, std::string_view value) {
    if (Node* n = ref.get()) change_attribute(br, n, a.attr, value);
}

JSVal reflect_set(JSRuntime* r, JSVal th, const JSVal* args, u32 argc, size_t index) {
    DomBridge* br = get_bridge(r);
    reflecting_element(r, br, th, index);
    if (argc == 0) r->throwTypeError("1 argument required, but only 0 present");
    const Reflected& a = reflected_attributes()[index];
    const ReflectRow& row = *a.row;
    const bool remove = (row.kind == Reflect::Bool && !isTruthy(args[0])) ||
                        (isNullish(args[0]) && (row.kind == Reflect::Nullable || (row.kind == Reflect::Words && !row.words->missing)));
    if (remove) {
        remove_attribute(br, unwrap_node(r, th), a.attr);
        return JS_UNDEF;
    }
    if (row.kind == Reflect::Bool) {
        change_attribute(br, unwrap_node(r, th), a.attr, "");
        return JS_UNDEF;
    }
    if (row.kind < Reflect::Long) {
        // toString() of a page can throw or remove the node, so nothing is held before it
        std::string value = row.kind == Reflect::NullIsEmpty && args[0] == JS_NULL ? std::string() : r->toString(args[0]);
        reflect_write(br, NodeRef(unwrap_node(r, th)), a, value);
        return JS_UNDEF;
    }
    double v = r->toNumberVal(args[0]);
    if (row.kind >= Reflect::Double) {
        if (!std::isfinite(v)) r->throwTypeError("The provided double value is non-finite.");
        if (row.kind == Reflect::PositiveDouble && v <= 0) return JS_UNDEF;
        const JSVal text = fromNum(v);
        reflect_write(br, NodeRef(unwrap_node(r, th)), a, r->toString(text));
        return JS_UNDEF;
    }
    const int32_t whole = vmToInt32(v);
    if (row.kind == Reflect::NonNegative && whole < 0) r->throwVal(makeDomError(r, "IndexSizeError", "The value provided is negative."));
    if (row.kind == Reflect::Positive && whole == 0)
        r->throwVal(makeDomError(r, "IndexSizeError", "The value provided is 0, which is an invalid size."));
    // An unsigned long over 2147483647 becomes the default
    const bool too_big = whole < 0 && row.kind != Reflect::Long;
    if (too_big || (row.kind == Reflect::PositiveOr && whole == 0)) v = row.def;
    else v = whole;
    reflect_write(br, NodeRef(unwrap_node(r, th)), a, std::to_string(static_cast<int64_t>(v)));
    return JS_UNDEF;
}

template <size_t I> JSVal reflect_getter(JSRuntime* r, JSVal th, const JSVal*, u32) { return reflect_get(r, th, I); }
template <size_t I> JSVal reflect_setter(JSRuntime* r, JSVal th, const JSVal* a, u32 argc) { return reflect_set(r, th, a, argc, I); }

struct ReflectFns { JSNativeFn get, set; };
template <size_t... I> const ReflectFns* reflect_functions(std::index_sequence<I...>) {
    static constexpr ReflectFns fns[] = {{reflect_getter<I>, reflect_setter<I>}...};
    return fns;
}

// "HTML" is HTMLElement, "SVG" SVGElement, "Element" itself, "Link" HTMLLinkElement
std::string element_interface(std::string_view name) {
    if (name == "Element") return "Element";
    if (name == "HTML" || name == "SVG" || name == "MathML") return std::string(name) + "Element";
    return "HTML" + std::string(name) + "Element";
}

// Defines one accessor on the prototype of each of these interfaces, unless the prelude has its own there
template <typename ProtoOf>
void define_on_interfaces(JSRuntime* rt, const ProtoOf& proto_of, std::string_view on, const char* name, JSNativeFn get, JSNativeFn set,
                          std::vector<const JSObject*>* protos = nullptr) {
    const u32 pid = rt->internProp(name);
    JSVal fns[2] = {JS_UNDEF, JS_UNDEF};
    GcFrame gf{rt->gcTop, fns, 2};
    rt->gcTop = &gf;
    fns[0] = make_native_fn(rt, get, name);
    if (set) {
        fns[1] = make_native_fn(rt, set, name);
        asPtr<JSClosure>(fns[1])->nativeLen = 1;
    }
    for (const std::string_view item : split_ws(on)) {
        JSObject* proto = proto_of(element_interface(item).c_str());
        if (proto && protos) protos->push_back(proto);
        if (!proto || rt->objHasOwnAcc(proto, pid) || rt->objHasOwn(proto, pid)) continue;
        rt->defineAccessor(proto, pid, fns[0], false);
        if (set) rt->defineAccessor(proto, pid, fns[1], true);
    }
    rt->gcTop = gf.prev;
}

template <typename ProtoOf> void install_reflected_attributes(JSRuntime* rt, const ProtoOf& proto_of) {
    const std::vector<Reflected>& all = reflected_attributes();
    const ReflectFns* fns = reflect_functions(std::make_index_sequence<reflected_count()>());
    auto& protos = get_bridge(rt)->reflect_protos;
    protos.assign(all.size(), {});
    for (size_t i = 0; i < all.size(); ++i)
        define_on_interfaces(rt, proto_of, all[i].row->on, all[i].name.c_str(), fns[i].get, fns[i].set, &protos[i]);
}
