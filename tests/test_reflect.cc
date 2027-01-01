// Regression tests for the attributes of the element interfaces (HTML 2.6.1 and the definition of each element)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"
#include "html/parser.h"
#include "js/js_engine.h"

#include <cstdio>
#include <memory>
#include <string>

void record_test_result(bool ok, const char* file, int line, const char* expr);
void run_reflect_tests();

namespace {

#define CHECK(cond) record_test_result((cond), __FILE__, __LINE__, #cond)

struct Page {
    std::unique_ptr<brwsr::Document> doc;
    brwsr::JsEngine js;

    explicit Page(const char* html) : doc(brwsr::parse_html(html)) {
        js.set_virtual_time(true);
        js.attach(doc.get(), "https://example.com/app/", 1280, 900);
    }
    std::string eval(const std::string& code) {
        std::string res, err;
        return js.eval(code, &res, &err) ? res : "error: " + err;
    }
    bool expect(const std::string& code, const char* want) {
        std::string got = eval(code);
        if (got != want) std::fprintf(stderr, "  got:  %s\n  want: %s\n", got.c_str(), want);
        return got == want;
    }
};

// Attributes of all element interfaces of the HTML Standard, those of HTMLElement first
constexpr const char* kAttributes =
    ": title lang translate dir hidden inert accessKey accessKeyLabel draggable spellcheck writingSuggestions autocapitalize autocorrect innerText "
    "outerText popover headingOffset headingReset dataset nonce autofocus tabIndex contentEditable enterKeyHint isContentEditable inputMode; Title: text; "
    "Base: href target; Link: href crossOrigin rel as relList media integrity hreflang type sizes imageSrcset imageSizes referrerPolicy blocking disabled "
    "fetchPriority charset rev target; Meta: name httpEquiv content media scheme; Style: disabled media blocking type; Quote: cite; OList: reversed start "
    "type compact; LI: value type; Anchor: download ping rel relList text referrerPolicy origin protocol username password host hostname port pathname "
    "search hash hreflang type href target coords charset name rev shape; Data: value; Time: dateTime; Area: origin protocol username password host "
    "hostname port pathname search hash hreflang type href target alt coords shape download ping rel relList referrerPolicy noHref; Mod: cite dateTime; "
    "Source: src type srcset sizes media width height; Image: alt src srcset sizes crossOrigin useMap isMap controls width height naturalWidth "
    "naturalHeight complete currentSrc referrerPolicy decoding loading fetchPriority name lowsrc align hspace vspace longDesc border; IFrame: src srcdoc "
    "name sandbox allow allowFullscreen width height referrerPolicy loading contentDocument contentWindow align scrolling frameBorder longDesc marginHeight "
    "marginWidth; Embed: src type width height align name; Object: data type name form width height contentDocument contentWindow willValidate validity "
    "validationMessage align archive code declare hspace standby vspace codeBase codeType useMap border; Video: width height videoWidth videoHeight poster "
    "playsInline; Track: kind src srclang label default readyState track; Media: error src srcObject currentSrc crossOrigin networkState preload buffered "
    "readyState seeking currentTime duration paused defaultPlaybackRate playbackRate preservesPitch played seekable ended autoplay loop controls volume "
    "muted defaultMuted loading audioTracks videoTracks textTracks; Map: name areas; Table: caption tHead tFoot tBodies rows align border frame rules "
    "summary width bgColor cellPadding cellSpacing; TableCol: span align ch chOff vAlign width; TableSection: rows align ch chOff vAlign; TableRow: "
    "rowIndex sectionRowIndex cells align ch chOff vAlign bgColor; TableCell: colSpan rowSpan headers cellIndex scope abbr align axis height width ch chOff "
    "noWrap vAlign bgColor; Form: acceptCharset action autocomplete enctype encoding method name noValidate target rel relList elements length; Label: form "
    "htmlFor control; Input: accept alpha alt autocomplete defaultChecked checked colorSpace dirName disabled form files formAction formEnctype formMethod "
    "formNoValidate formTarget height indeterminate list max maxLength min minLength multiple name pattern placeholder readOnly required size src step type "
    "defaultValue value valueAsDate valueAsNumber width willValidate validity validationMessage labels selectionStart selectionEnd selectionDirection "
    "popoverTargetElement popoverTargetAction align useMap; Button: command commandForElement disabled form formAction formEnctype formMethod "
    "formNoValidate formTarget name type value willValidate validity validationMessage labels popoverTargetElement popoverTargetAction; Select: "
    "autocomplete disabled form multiple name required size type options length selectedOptions selectedIndex value willValidate validity validationMessage "
    "labels; DataList: options; OptGroup: disabled label; Option: disabled form label defaultSelected selected value text index; TextArea: autocomplete "
    "cols dirName disabled form maxLength minLength name placeholder readOnly required rows wrap type defaultValue value textLength willValidate validity "
    "validationMessage labels selectionStart selectionEnd selectionDirection; Output: htmlFor form name type defaultValue value willValidate validity "
    "validationMessage labels; Progress: value max position labels; Meter: value min max low high optimum labels; FieldSet: disabled form name type "
    "elements willValidate validity validationMessage; Legend: form align; Details: name open; Dialog: open returnValue closedBy; Script: type src noModule "
    "async defer blocking crossOrigin referrerPolicy integrity fetchPriority text charset event htmlFor; Template: content shadowRootMode "
    "shadowRootDelegatesFocus shadowRootSlotAssignment shadowRootClonable shadowRootSerializable shadowRootCustomElementRegistry; Slot: name; Canvas: width "
    "height; Marquee: behavior bgColor direction height hspace loop scrollAmount scrollDelay trueSpeed vspace width; FrameSet: cols rows; Frame: name "
    "scrolling src frameBorder longDesc noResize contentDocument contentWindow marginHeight marginWidth; Body: text link vLink aLink bgColor background; "
    "BR: clear; TableCaption: align; Directory: compact; Div: align; DList: compact; Font: color face size; Heading: align; HR: align color noShade size "
    "width; Html: version; Menu: compact; Paragraph: align; Param: name value type valueType; Pre: width; UList: compact type";

// Their function is missing, so they are missing as well and pages keep their own replacement
constexpr const char* kLeftOut =
    ".inert .headingOffset .headingReset .writingSuggestions .autocapitalize .autocorrect Link.blocking Style.blocking Script.blocking "
    "Image.controls Media.loading Input.alpha Input.colorSpace Button.command Button.commandForElement Dialog.closedBy Template.shadowRootMode "
    "Template.shadowRootDelegatesFocus Template.shadowRootSlotAssignment Template.shadowRootClonable Template.shadowRootSerializable "
    "Template.shadowRootCustomElementRegistry .accessKeyLabel Object.contentDocument Object.contentWindow "
    "Track.readyState Track.track Media.preservesPitch Media.audioTracks Media.videoTracks";

void test_interfaces() {
    Page p("<html><body></body></html>");
    p.eval(std::string("window.left = new Set('") + kLeftOut + "'.split(' ')); window.of = new Map('" + kAttributes +
           "'.split('; ').map(row => { const [on, names] = row.split(': '); return [on, new Set(names.split(' '))]; }));"
           "window.all = new Set([...of.values()].flatMap(s => [...s])); for (const old of ['Marquee', 'Frame']) of.delete(old);"
           "window.proto = on => window['HTML' + on + 'Element'].prototype;");
    CHECK(p.expect("of.size > 60 && all.size > 250 && of.get('').has('title')", "true"));
    CHECK(p.expect("[...of.keys()].filter(on => typeof window['HTML' + on + 'Element'] !== 'function').join()", ""));
    // Each is an own accessor of its interface
    CHECK(p.expect("[...of].flatMap(([on, names]) => [...names].filter(n => { const d = Object.getOwnPropertyDescriptor(proto(on), n);"
                   "  return !(d && typeof d.get === 'function' && d.enumerable && d.configurable) && !left.has(on + '.' + n); }).map(n => on + '.' + n)).join(' ')", ""));
    CHECK(p.expect("[...left].filter(k => { const [on, n] = k.split('.'); return n in proto(on); }).join(' ')", ""));
    // and of no other
    CHECK(p.expect("[...of].flatMap(([on, names]) => [...all].filter(n => !names.has(n) && Object.hasOwn(proto(on), n)).map(n => on + '.' + n)).join(' ')", ""));
    CHECK(p.expect("(() => { const div = document.createElement('div'), span = document.createElement('span'), own = of.get('');"
                   "  return [...all].filter(n => !own.has(n) && (n in span || (n in div && n !== 'align'))).join(' '); })()", ""));
    CHECK(p.expect("['getContext', 'toDataURL', 'toBlob', 'insertRow', 'insertCell', 'assignedNodes', 'sheet', 'target', 'src', 'value'].filter(n => n in document.createElement('div')).join()", ""));
}

void test_values() {
    Page p("<html><head><base href='https://example.com/dir/'></head><body></body></html>");
    // Each row: element, property, [attribute, value of the property]...
    CHECK(p.expect(R"JS((() => {
        const rows = [
            ['ol', 'start', [null, 1], ['7', 7], [' -3x', -3], ['x', 1], ['99999999999', 1]],
            ['li', 'value', [null, 0], ['+4', 4]],
            ['input', 'maxLength', [null, -1], ['5', 5], ['-5', -1]],
            ['input', 'size', [null, 20], ['0', 20], ['3', 3]],
            ['textarea', 'cols', [null, 20], ['0', 20], ['9', 9]],
            ['td', 'colSpan', [null, 1], ['0', 1], ['5000', 1000], ['3', 3]],
            ['td', 'rowSpan', [null, 1], ['0', 0], ['99999', 65534]],
            ['progress', 'max', [null, 1], ['-2', 1], ['2.5', 2.5]],
            ['progress', 'value', [null, 0], ['5', 1], ['0.5', 0.5]],
            ['input', 'type', [null, 'text'], ['EMAIL', 'email'], ['nonsense', 'text']],
            ['button', 'type', [null, 'submit'], ['Reset', 'reset'], ['x', 'submit']],
            ['form', 'method', [null, 'get'], ['POST', 'post'], ['put', 'get']],
            ['form', 'autocomplete', [null, 'on'], ['off', 'off']],
            ['img', 'crossOrigin', [null, null], ['', 'anonymous'], ['use-credentials', 'use-credentials']],
            ['img', 'loading', [null, 'eager'], ['LAZY', 'lazy']],
            ['a', 'referrerPolicy', [null, ''], ['origin', 'origin'], ['bad', '']],
            ['a', 'href', [null, ''], ['x', 'https://example.com/dir/x'], ['', 'https://example.com/dir/']],
            ['script', 'src', [null, ''], ['s.js', 'https://example.com/dir/s.js']],
            ['form', 'action', [null, 'https://example.com/app/'], ['go', 'https://example.com/dir/go']],
            ['a', 'target', [null, ''], ['_blank', '_blank']],
            ['link', 'rel', [null, ''], ['next', 'next']],
            ['label', 'htmlFor', [null, ''], ['i', 'i']],
            ['meta', 'httpEquiv', [null, ''], ['refresh', 'refresh']],
            ['script', 'defer', [null, false], ['', true], ['false', true]],
            ['div', 'dir', [null, ''], ['RTL', 'rtl'], ['up', '']],
            ['div', 'tabIndex', [null, -1], ['2', 2]],
            ['button', 'tabIndex', [null, 0]],
            ['div', 'hidden', [null, false], ['', true], ['until-found', 'until-found']],
            ['div', 'ariaLabel', [null, null], ['', '']],
        ];
        const bad = [];
        for (const [tag, prop, ...cases] of rows) for (const [text, want] of cases) {
            const el = document.createElement(tag), attr = { htmlFor: 'for', httpEquiv: 'http-equiv', ariaLabel: 'aria-label' }[prop] || prop.toLowerCase();
            if (text !== null) el.setAttribute(attr, text);
            if (el[prop] !== want) bad.push(tag + '.' + prop + '=' + text + ': ' + el[prop]);
        }
        return bad.join('; ');
    })())JS", ""));
    CHECK(p.expect(R"JS((() => {
        const out = [], thrown = f => { try { f(); return 'none'; } catch (e) { return e.name; } }, make = t => document.createElement(t);
        const a = make('a'); a.target = 5; a.relList.add('x', 'y'); a.rel += ' z'; out.push(a.getAttribute('target'), a.rel, a.relList.length, a.relList === a.relList);
        const i = make('input'); i.required = 'yes'; i.required = false; out.push(i.hasAttribute('required'));
        out.push(thrown(() => { i.maxLength = -1; }), thrown(() => { i.size = 0; }), i.hasAttribute('maxlength'));
        const img = make('img'); img.crossOrigin = 'anonymous'; img.crossOrigin = null; out.push(img.hasAttribute('crossorigin'));
        const d = make('div'); d.ariaLabel = 'x'; d.ariaLabel = null; out.push(d.hasAttribute('aria-label'));
        const o = make('option'); o.innerHTML = ' a  b '; out.push(o.value, o.text, o.label); o.value = 'v'; out.push(o.value);
        out.push(thrown(() => Object.getOwnPropertyDescriptor(HTMLAnchorElement.prototype, 'target').get.call(make('div'))));
        return out.join('|');
    })())JS", "5|x y z|3|true|false|IndexSizeError|IndexSizeError|false|false|false|a b|a b|a b|v|TypeError"));
    // Of the elements themselves
    CHECK(p.expect(R"JS((() => {
        const make = t => document.createElement(t), out = [], s = make('script');
        out.push(s.async); s.async = false; out.push(s.async, s.hasAttribute('async')); s.async = true; out.push(s.async, s.getAttribute('async') === '');
        const t = document.createElement('div'); t.innerHTML = '<script></script>'; out.push(t.firstChild.async);
        document.body.innerHTML = '<form id=f></form><input id=i form=f value=v><select id=s multiple><option>1</select><textarea id=t>q</textarea>';
        const [i, sel, ta] = ['i', 's', 't'].map(id => document.getElementById(id));
        out.push(i.form.id, sel.form === null, sel.type, ta.type, ta.defaultValue);
        i.value = 'typed'; out.push(i.defaultValue, i.value); ta.value = null; out.push(ta.value === '', ta.defaultValue);
        i.type = 'checkbox'; out.push(i.selectionStart);
        const a = make('area'); a.href = 'https://h.example:81/x?q#h'; a.port = ''; out.push(a.host, a.hash, String(a), a.origin);
        const c = make('canvas'); c.width = 20; out.push(c.width, c.height); c.setAttribute('width', 'no'); out.push(c.width);
        return out.join('|');
    })())JS", "true|false|false|true|true|false|f|true|select-multiple|textarea|q|v|typed|true|q||h.example|#h|https://h.example/x?q#h|https://h.example|20|150|300"));
}

// A consent script wraps the accessors of <script>: page code goes through its own ones, the browser does not
void test_replaced_accessors() {
    Page p("<html><body><form id=f><input id=i name=n value=v required><input id=c type=checkbox name=k value=on checked></form></body></html>");
    CHECK(p.expect(R"JS((() => {
        const seen = [], P = HTMLScriptElement.prototype;
        for (const name of ['src', 'type', 'async']) {
            const d = Object.getOwnPropertyDescriptor(P, name);
            Object.defineProperty(P, name, { configurable: true, enumerable: true, get() { seen.push('get ' + name); return d.get.call(this); },
                set(v) { seen.push('set ' + name); d.set.call(this, v); } });
        }
        const s = document.createElement('script');
        s.src = '/x.js'; s.type = 'text/plain'; s.async = true;
        return [s.src, s.type, s.getAttribute('type'), s.async, seen.join()].join('|');
    })())JS", "https://example.com/x.js|text/plain|text/plain|true|set src,set type,set async,get src,get type,get async"));
    CHECK(p.expect(R"JS((() => {
        const seen = new Set(), wrap = (C, names) => { for (const name of names) {
            const d = Object.getOwnPropertyDescriptor(C.prototype, name);
            Object.defineProperty(C.prototype, name, { configurable: true, enumerable: true, get() { seen.add(name); return d.get.call(this); }, set(v) { seen.add(name); d.set.call(this, v); } });
        } };
        wrap(HTMLInputElement, ['value', 'checked', 'type', 'name', 'disabled', 'required', 'min', 'max', 'pattern']);
        wrap(HTMLAnchorElement, ['href']); wrap(HTMLLinkElement, ['href', 'rel', 'media']);
        const f = document.getElementById('f'), i = document.getElementById('i'), a = document.createElement('a');
        a.setAttribute('href', '/p?q'); document.createElement('link').sheet;
        const data = [...new FormData(f)].join(';');
        return [data, i.validity.valid, f.checkValidity(), a.pathname, String(a), [...seen].join()].join('|');
    })())JS", "n,v;k,on|true|true|/p|https://example.com/p?q|"));
}

// What Chromium answers for the members that are more than an attribute
void test_members() {
    Page p(R"(<html><head><title id=ti>T&lt;b&gt;</title></head><body><form id=f><select id=s><option id=o1> a  b </option><option id=o2 value=v label=L>t</option>
<optgroup><option id=o3>c</option></optgroup></select><output id=out>x<b>y</b></output><fieldset id=fs><input id=i1><input type=image><button id=bt></button></fieldset></form>
<map id=mp><area id=ar></map><datalist id=dl><option id=d1></datalist><div id=dv><p>a</p></div><svg><style id=st>a{}</style></svg><canvas id=cv width=2 height=2></canvas></body></html>)");
    p.eval("var $ = (id) => document.getElementById(id), ids = (list) => [...list].map(e => e.id).join(), fails = (f) => { try { f(); return 'no'; } catch (e) { return e.name; } };");
    CHECK(p.expect("[$('ti').text, ids($('mp').areas), ids($('dl').options), ids($('fs').elements), !!$('st').sheet, $('st') instanceof SVGStyleElement].join('|')",
                   "T<b>|ar|d1|i1,bt|true|true"));
    CHECK(p.expect(R"JS((() => { // the list of options changes its <select>
        const s = $('s'), o = s.options, out = [o instanceof HTMLOptionsCollection, o === s.options, ids(o), o.length, o.item(1).id, o.o3.id];
        o.add(new Option('n', '1'), 1); out.push(s.length, o[1].text);
        s.add(new Option('last')); out.push(o[4].value);
        s.remove(0); out.push(o[0].text, s.isConnected);
        o[0] = new Option('r'); out.push(o[0].text, o.length);
        o[5] = new Option('far'); out.push(o.length, o[4].outerHTML);
        o[5] = null; out.push(s.length);
        o.selectedIndex = 2; out.push(s.value);
        o.length = 1; out.push(s.options.length, s.querySelectorAll('optgroup').length);
        s.length = 0; out.push(o.length, fails(() => s.add(document.createElement('p'))), fails(() => { o[0] = {}; }));
        return out.join('|'); })())JS", "true|true|o1,o2,o3|3|o2|o3|4|n|last|n|true|r|4|6|<option></option>|5|c|1|1|0|TypeError|TypeError"));
    CHECK(p.expect("new Option('T', 'V', true, false).outerHTML + new Option().outerHTML + new Option('T', 'V', true).selected + new Option('T', 'V', false, true).selected",
                   "<option value=\"V\" selected=\"\">T</option><option></option>falsetrue"));
    CHECK(p.expect("(() => { const o = $('out'); o.value = 'z'; const a = [o.value, o.defaultValue, o.innerHTML]; o.defaultValue = 'q'; a.push(o.value, o.defaultValue);"
                   "$('f').reset(); a.push(o.value, o.innerHTML); o.defaultValue = 'w'; a.push(o.value); return a.join(); })()", "z,xy,z,z,q,q,q,w"));
    CHECK(p.expect("(() => { const d = document.createElement('div'); d.innerHTML = 'a<b>x</b>c'; d.firstElementChild.outerText = 'p\\nq';"
                   "return d.innerHTML + d.childNodes.length + fails(() => { d.outerText = ''; }); })()", "ap<br>qc3NoModificationAllowedError"));
    CHECK(p.expect("[$('dv').getHTML(), Node.ENTITY_NODE, $('dv').NOTATION_NODE, HTMLMediaElement.prototype.HAVE_ENOUGH_DATA, document.createElement('video').NETWORK_IDLE].join()",
                   "<p>a</p>,6,12,4,1"));
    CHECK(p.expect("[$('dv').hasPointerCapture(1), fails(() => $('dv').setPointerCapture(77)), fails(() => $('dv').releasePointerCapture(77)), fails(() => $('dv').setPointerCapture()),"
                   "fails(() => document.createElement('p').setPointerCapture(1))].join()", "false,NotFoundError,NotFoundError,TypeError,InvalidStateError"));
    CHECK(p.expect("fails(() => $('cv').toBlob())", "TypeError"));
    p.eval("var blobs = []; $('cv').toBlob(b => { blobs.push(b.type, b.size > 50); }); $('cv').width = 0; $('cv').toBlob(b => blobs.push(b));");
    p.js.tick_timers(20.0);
    CHECK(p.expect("blobs.join()", "image/png,true,"));
}

// What a browser object keeps for itself is not to be seen by a page
void test_no_own_properties() {
    Page p("<html><body><p id=e>text</p><iframe id=f srcdoc='<p>x</p>'></iframe></body></html>");
    p.eval("var own = (o, but = []) => [...Object.getOwnPropertyNames(o), ...Object.getOwnPropertySymbols(o).map(String), ...Object.keys(o)].filter((n) => !but.includes(n)).join();"
           "e.style.color; e.classList; e.dataset; e.addEventListener('x', () => {}); e.getClientRects();");
    CHECK(p.expect("own(document, ['location'])", ""));
    CHECK(p.expect("document.createElement('p'); document.title = 'x'; document.cookie; document.fonts; document.styleSheets; document.adoptedStyleSheets = []; own(document, ['location'])", ""));
    CHECK(p.expect("own(f.contentDocument, ['location'])", ""));
    CHECK(p.expect("own(new DOMParser().parseFromString('<p>', 'text/html')) + own(new DOMParser().parseFromString('<p/>', 'text/xml')) + own(document.implementation.createHTMLDocument(''))", ""));
    CHECK(p.expect("own(e) + own(e.firstChild) + own(document.createComment('')) + own(document.createDocumentFragment()) + own(e.attachShadow({mode: 'open'}))", ""));
    CHECK(p.expect("var r = document.createRange(); r.selectNode(e); own(r) + own(r.cloneRange()) + own(new StaticRange({startContainer: e, startOffset: 0, endContainer: e, endOffset: 0}))", ""));
    CHECK(p.expect("own(document.createTreeWalker(e)) + own(document.createNodeIterator(e)) + own(getSelection())", ""));
    CHECK(p.expect("[r.startContainer === document.body, r.startOffset, r.endOffset, r.collapsed].join()", "true,0,1,false"));
    CHECK(p.expect("[document, r, document.createTreeWalker(e)].map((o) => JSON.stringify(Object.keys(o))).join()", "[\"location\"],[],[]"));
    CHECK(p.expect("[[Range, 'startContainer', AbstractRange], [Document, 'hidden', Document], [Document, 'visibilityState', Document], [Document, 'readyState', Document], [TreeWalker, 'currentNode', TreeWalker], [HTMLElement, 'offsetWidth', HTMLElement], [XMLHttpRequest, 'onreadystatechange', XMLHttpRequest], [Screen, 'width', Screen], [History, 'state', History]]"
                   ".filter(([, name, C]) => !Object.getOwnPropertyDescriptor(C.prototype, name).get).length", "0"));
    // Everything a script can make, and what the page has
    CHECK(p.expect(R"JS((() => { const of = (s, ...a) => s.split(' ').filter((n) => typeof window[n] === 'function').map((n) => [n, () => new window[n](...a)]), port = new MessageChannel().port1, tx = { video: 1 };
        const all = [...of('Headers Blob FileReader XMLHttpRequest MessageChannel MediaSource MediaStream RTCPeerConnection AbortController DataTransfer EventTarget FormData DOMParser XMLSerializer TransformStream TextEncoderStream TextDecoderStream ReadableStream WritableStream URLSearchParams Range Document DocumentFragment Text Comment DOMPoint DOMRect DOMMatrix DOMQuad DOMPointReadOnly DOMRectReadOnly Path2D CSSStyleSheet Image Audio Option AudioContext PerformanceTiming'),
            ...of('Event CustomEvent MouseEvent KeyboardEvent BroadcastChannel PerformanceMark', 'x'), ...of('PerformanceObserver IntersectionObserver ResizeObserver MutationObserver', () => {}), ...of('CompressionStream DecompressionStream', 'gzip'), ...of('ImageData OffscreenCanvas', 2, 2),
            ...of('ByteLengthQueuingStrategy CountQueuingStrategy', { highWaterMark: 1 }), ...of('FontFace', 'f', 'url(x)'), ...of('File', [], 'f'), ...of('Request', 'https://example.com/x'), ...of('Response', 'x'), ...of('WebSocket EventSource', 'wss://127.0.0.1:1/'), ...of('ClipboardItem', { 'text/plain': 'x' }),
            ...of('RTCSessionDescription', { type: 'offer', sdp: '' }), ...of('RTCIceCandidate', { candidate: '' }), ...of('Touch', { identifier: 1, target: e }),
            ['measure', () => performance.measure('m')], ['navigation', () => performance.getEntriesByType('navigation')[0]], ['performance', () => performance], ['gradient', () => document.createElement('canvas').getContext('2d').createLinearGradient(0, 0, 1, 1)], ['2d', () => document.createElement('canvas').getContext('2d')],
            ['range', () => IDBKeyRange.only(1)], ['open', () => indexedDB.open('own')], ['viewport', () => visualViewport], ['rect', () => e.getBoundingClientRect()], ['fonts', () => document.fonts], ['file list', () => document.createElement('input').files], ['validity', () => document.createElement('input').validity],
            ['attribute', () => e.getAttributeNode('id')], ['rule', () => { const s = new CSSStyleSheet(); s.insertRule('a{top:0}'); return s.cssRules[0]; }], ['media list', () => matchMedia('all')], ['port', () => port], ['signal', () => AbortSignal.abort()], ['internals', () => document.createElement('p').attachShadow({ mode: 'open' })]];
        return all.map(([n, make]) => { const names = own(make(), ['isTrusted']); return names && n + ': ' + names; }).filter(Boolean).join(' | '); })())JS", ""));
    CHECK(p.expect("var q = new DOMRect(1, 2, -3, 4); q.x = 5; var b = new Blob(['ab'], {type: 't/x'}); b.size = 9; [q.left, q.right, q.bottom, JSON.stringify(q), b.size, b.type, structuredClone(q).x].join('|')",
                   "2|5|6|{\"x\":5,\"y\":2,\"width\":-3,\"height\":4,\"top\":2,\"right\":5,\"bottom\":6,\"left\":2}|2|t/x|5"));
    CHECK(p.expect("own(screen) + own(screen.orientation) + own(history) + own(crypto) + own(crypto.subtle) + own(navigator)", ""));
    CHECK(p.expect("var calls = [], push = History.prototype.pushState; History.prototype.pushState = function(s, t, u) { calls.push(u); return push.apply(this, arguments); }; history.pushState({a: 1}, '', '#k'); history.scrollRestoration = 'x';"
                   "[calls, location.hash, history.state.a, history.scrollRestoration, screen.width > 0, screen.orientation.angle, screen instanceof Screen, crypto instanceof Crypto, crypto.randomUUID().length].join()", "#k,#k,1,auto,true,0,true,true,36"));
    CHECK(p.expect("var w = new FileReader(), h = () => 1; w.onload = h; var was = w.onload === h; w.onload = 5; [was, w.onload, w.onerror, 'onload' in w, Object.hasOwn(w, 'onload')].join()", "true,,,true,false"));
    CHECK(p.expect("[document.readyState, f.contentDocument.doctype, f.contentDocument.defaultView === f.contentWindow, f.contentDocument.URL, f.contentDocument.querySelector('p').textContent, f.contentDocument.hidden].join()",
                   "interactive,,true,about:srcdoc,x,false"));
}

} // namespace

void run_reflect_tests() {
    if (!brwsr::JsEngine().available()) return;
    test_interfaces();
    test_values();
    test_replaced_accessors();
    test_members();
    test_no_own_properties();
}
