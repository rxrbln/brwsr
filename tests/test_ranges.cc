// Ranges and selections that follow the changes of the DOM
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"

#include <cstdio>
#include <string>
#include <utility>
#include <vector>

void record_test_result(bool ok, const char* file, int line, const char* expr);
void run_range_tests();

using namespace brwsr;

namespace {

#define CHECK(cond) record_test_result((cond), __FILE__, __LINE__, #cond)

struct Page {
    Browser b{400, 300, true};
    explicit Page(const std::string& html) {
        b.load_html("<!doctype html><style>body { margin: 0 }</style>" + html, Url::parse("https://range.test/"));
        b.update();
    }
    std::string eval(const std::string& js) {
        std::string res, err;
        if (!b.js_engine().eval(js, &res, &err)) res = "error: " + err;
        return res;
    }
    bool expect(const std::string& js, const std::string& want) {
        const std::string got = eval(js);
        if (got != want) std::fprintf(stderr, "  got:  %s\n  want: %s\n", got.c_str(), want.c_str());
        return got == want;
    }
    void key(KeyCode key, bool ctrl = false, bool shift = false) {
        InputEvent ev{};
        ev.type = EventType::KeyDown;
        ev.key = key;
        ev.set_primary(ctrl);
        ev.shift = shift;
        b.handle_event(ev);
        ev.type = EventType::KeyUp;
        b.handle_event(ev);
    }
    void type(std::string_view text) {
        InputEvent ev{};
        ev.type = EventType::TextInput;
        ev.text = std::string(text);
        b.handle_event(ev);
    }
    void mouse(EventType type, int x, int y, uint32_t buttons) {
        InputEvent ev{};
        ev.type = type;
        ev.x = x;
        ev.y = y;
        ev.buttons_mask = buttons;
        b.handle_event(ev);
    }
};

// Each case is a change of <p id=a>ab<b id=b>cdef</b><i id=i></i>gh</p><p id=q>xyz</p>, and where Chromium has the range then
void test_changes() {
    Page p("<div id=h></div>");
    p.eval(R"js(
var h = document.getElementById('h'), D = document;
function nm(n) { return !n ? 'null' : n.id ? '#' + n.id : n.nodeType === 1 ? n.tagName : n.nodeType === 3 ? '"' + n.data + '"' : n.nodeName; }
function rg(r) { return nm(r.startContainer) + ',' + r.startOffset + ',' + nm(r.endContainer) + ',' + r.endOffset; }
function R(a, i, b, j) { var r = D.createRange(); r.setStart(a, i); r.setEnd(b, j); return r; }
function t(name, f) { var v; h.innerHTML = '<p id=a>ab<b id=b>cdef</b><i id=i></i>gh</p><p id=q>xyz</p>'; try { v = f(a = D.getElementById('a'), b = D.getElementById('b'), q = D.getElementById('q')); } catch (e) { v = e.name; } return ((v && v.startContainer ? rg(v) : Array.isArray(v) ? v.map(x => x && x.startContainer ? rg(x) : x).join(' | ') : v)); }
var T = (n) => n.firstChild;
var S = getSelection(), sel = () => S.rangeCount + ',' + nm(S.anchorNode) + ',' + S.anchorOffset + ',' + nm(S.focusNode) + ',' + S.focusOffset + ',' + S.type;
)js");
    const std::pair<const char*, const char*> cases[] = {
        {R"js(t('insert before', (a) => { var r = R(a, 1, a, 3); a.insertBefore(D.createElement('u'), T(a)); return r; }))js",
         R"js(#a,2,#a,4)js"},
        {R"js(t('insert at the start', (a) => { var r = R(a, 1, a, 3); a.insertBefore(D.createElement('u'), a.childNodes[1]); return r; }))js",
         R"js(#a,1,#a,4)js"},
        {R"js(t('insert at the end', (a) => { var r = R(a, 1, a, 3); a.insertBefore(D.createElement('u'), a.childNodes[3]); return r; }))js",
         R"js(#a,1,#a,3)js"},
        {R"js(t('insert inside', (a) => { var r = R(a, 1, a, 3); a.insertBefore(D.createElement('u'), a.childNodes[2]); return r; }))js",
         R"js(#a,1,#a,4)js"},
        {R"js(t('append', (a) => { var r = R(a, 0, a, 4); a.appendChild(D.createElement('u')); return r; }))js",
         R"js(#a,0,#a,4)js"},
        {R"js(t('collapsed insert', (a) => { var r = R(a, 2, a, 2); a.insertBefore(D.createElement('u'), a.childNodes[2]); return r; }))js",
         R"js(#a,2,#a,2)js"},
        {R"js(t('insert fragment', (a) => { var r = R(a, 1, a, 3), f = D.createDocumentFragment(); f.append('1', '2', '3'); a.insertBefore(f, T(a)); return r; }))js",
         R"js(#a,4,#a,6)js"},
        {R"js(t('points in the fragment', (a, b) => { var f = D.createDocumentFragment(); f.append('123', D.createElement('u')); var r = R(f, 1, f, 2), s = R(T(f), 1, T(f), 2); a.appendChild(f); return [r, s]; }))js",
         R"js(#document-fragment,0,#document-fragment,0 | #document-fragment,0,#document-fragment,0)js"},
        {R"js(t('remove before', (a) => { var r = R(a, 1, a, 3); T(a).remove(); return r; }))js",
         R"js(#a,0,#a,2)js"},
        {R"js(t('remove first inside', (a) => { var r = R(a, 1, a, 3); a.childNodes[1].remove(); return r; }))js",
         R"js(#a,1,#a,2)js"},
        {R"js(t('remove last inside', (a) => { var r = R(a, 1, a, 3); a.childNodes[2].remove(); return r; }))js",
         R"js(#a,1,#a,2)js"},
        {R"js(t('remove after', (a) => { var r = R(a, 1, a, 3); a.childNodes[3].remove(); return r; }))js",
         R"js(#a,1,#a,3)js"},
        {R"js(t('remove around', (a, b) => { var r = R(T(b), 1, T(b), 3); b.remove(); return r; }))js",
         R"js(#a,1,#a,1)js"},
        {R"js(t('remove around the start', (a, b, q) => { var r = R(T(b), 1, T(q), 2); a.remove(); return r; }))js",
         R"js(#h,0,"xyz",2)js"},
        {R"js(t('remove around the end', (a, b, q) => { var r = R(T(b), 1, T(q), 2); q.remove(); return r; }))js",
         R"js("cdef",1,#h,1)js"},
        {R"js(t('move the element', (a, b, q) => { var r = R(T(b), 1, T(b), 3), s = R(a, 1, a, 2); q.appendChild(b); return [r, s]; }))js",
         R"js(#a,1,#a,1 | #a,1,#a,1)js"},
        {R"js(t('move to its place', (a, b) => { var r = R(T(b), 1, T(b), 3); a.insertBefore(b, b.nextSibling); return r; }))js",
         R"js(#a,1,#a,1)js"},
        {R"js(t('replaceChild', (a, b) => { var r = R(T(b), 1, T(b), 3), s = R(a, 1, a, 2), u = R(a, 2, a, 4); a.replaceChild(D.createElement('u'), b); return [r, s, u]; }))js",
         R"js(#a,1,#a,1 | #a,1,#a,1 | #a,1,#a,4)js"},
        {R"js(t('replaceWith', (a, b) => { var r = R(T(b), 1, T(b), 3), s = R(a, 1, a, 2), u = R(a, 2, a, 4); b.replaceWith('1', '2'); return [r, s, u]; }))js",
         R"js(#a,1,#a,1 | #a,1,#a,1 | #a,1,#a,5)js"},
        {R"js(t('replaceChildren', (a, b) => { var r = R(T(b), 1, T(b), 3), s = R(a, 1, a, 2); a.replaceChildren('1', '2', '3'); return [r, s]; }))js",
         R"js(#a,0,#a,0 | #a,0,#a,0)js"},
        {R"js(t('innerHTML', (a, b) => { var r = R(T(b), 1, a, 3); a.innerHTML = '<u>1</u>2'; return r; }))js",
         R"js(#a,0,#a,0)js"},
        {R"js(t('outerHTML', (a, b) => { var r = R(T(b), 1, a, 3), s = R(a, 1, a, 2); b.outerHTML = '<u>1</u>2'; return [r, s]; }))js",
         R"js(#a,1,#a,4 | #a,1,#a,1)js"},
        {R"js(t('insertAdjacentHTML', (a, b) => { var r = R(a, 1, a, 2); b.insertAdjacentHTML('beforebegin', '<u>1</u>2'); b.insertAdjacentHTML('afterend', '<u>1</u>2'); return r; }))js",
         R"js(#a,1,#a,4)js"},
        {R"js(t('textContent', (a, b) => { var r = R(T(b), 1, a, 3); a.textContent = 'new'; return r; }))js",
         R"js(#a,0,#a,0)js"},
        {R"js(t('textContent empty', (a, b) => { var r = R(a, 1, a, 3); a.textContent = ''; return r; }))js",
         R"js(#a,0,#a,0)js"},
        {R"js(t('before, after', (a, b) => { var r = R(a, 1, a, 2); b.before('1', '2'); b.after('3', '4'); return r; }))js",
         R"js(#a,1,#a,4)js"},
        {R"js(t('insertData before', (a, b) => { var r = R(T(b), 1, T(b), 3); T(b).insertData(0, 'XX'); return r; }))js",
         R"js("XXcdef",3,"XXcdef",5)js"},
        {R"js(t('insertData at the start', (a, b) => { var r = R(T(b), 1, T(b), 3); T(b).insertData(1, 'XX'); return r; }))js",
         R"js("cXXdef",1,"cXXdef",5)js"},
        {R"js(t('insertData at the end', (a, b) => { var r = R(T(b), 1, T(b), 3); T(b).insertData(3, 'XX'); return r; }))js",
         R"js("cdeXXf",1,"cdeXXf",3)js"},
        {R"js(t('insertData after', (a, b) => { var r = R(T(b), 1, T(b), 3); T(b).insertData(4, 'XX'); return r; }))js",
         R"js("cdefXX",1,"cdefXX",3)js"},
        {R"js(t('deleteData over the start', (a, b) => { var r = R(T(b), 1, T(b), 3); T(b).deleteData(0, 2); return r; }))js",
         R"js("ef",0,"ef",1)js"},
        {R"js(t('deleteData over all', (a, b) => { var r = R(T(b), 1, T(b), 3); T(b).deleteData(0, 99); return r; }))js",
         R"js("",0,"",0)js"},
        {R"js(t('deleteData inside', (a, b) => { var r = R(T(b), 1, T(b), 4); T(b).deleteData(2, 1); return r; }))js",
         R"js("cdf",1,"cdf",3)js"},
        {R"js(t('replaceData', (a, b) => { var r = R(T(b), 1, T(b), 4), s = R(T(b), 2, T(b), 3); T(b).replaceData(1, 2, 'XXXX'); return [r, s]; }))js",
         R"js("cXXXXf",1,"cXXXXf",6 | "cXXXXf",1,"cXXXXf",1)js"},
        {R"js(t('appendData', (a, b) => { var r = R(T(b), 1, T(b), 4); T(b).appendData('XX'); return r; }))js",
         R"js("cdefXX",1,"cdefXX",4)js"},
        {R"js(t('data', (a, b) => { var r = R(T(b), 1, T(b), 3); T(b).data = 'longer than before'; return r; }))js",
         R"js("longer than before",0,"longer than before",0)js"},
        {R"js(t('the same data', (a, b) => { var r = R(T(b), 1, T(b), 3); T(b).data = T(b).data; return r; }))js",
         R"js("cdef",0,"cdef",0)js"},
        {R"js(t('nodeValue', (a, b) => { var r = R(T(b), 1, T(b), 3); T(b).nodeValue = 'zz'; return r; }))js",
         R"js("zz",0,"zz",0)js"},
        {R"js(t('textContent of a text', (a, b) => { var r = R(T(b), 1, T(b), 3); T(b).textContent = 'zz'; return r; }))js",
         R"js("zz",0,"zz",0)js"},
        {R"js(t('data +=', (a, b) => { var r = R(T(b), 1, T(b), 3); T(b).data += 'zz'; return r; }))js",
         R"js("cdefzz",0,"cdefzz",0)js"},
        {R"js(t('comment', (a) => { var c = D.createComment('0123456'); a.appendChild(c); var r = R(c, 2, c, 5); c.deleteData(0, 1); c.insertData(3, 'XX'); return [r.startOffset, r.endOffset]; }))js",
         R"js(1 | 6)js"},
        {R"js(t('characters of two units', (a, b) => { T(b).data = 'a\u{1F600}b\u00e9c'; var r = R(T(b), 3, T(b), 5); T(b).insertData(0, '\u{1F601}\u20ac'); return [r, r.toString()]; }))js",
         R"js("😁€a😀béc",6,"😁€a😀béc",8 | bé)js"},
        {R"js(t('split before', (a, b) => { var r = R(T(b), 1, T(b), 3); T(b).splitText(0); return r; }))js",
         R"js("cdef",1,"cdef",3)js"},
        {R"js(t('split inside', (a, b) => { var r = R(T(b), 1, T(b), 3); T(b).splitText(2); return r; }))js",
         R"js("cd",1,"ef",1)js"},
        {R"js(t('split at the start', (a, b) => { var r = R(T(b), 1, T(b), 3); T(b).splitText(1); return r; }))js",
         R"js("c",1,"def",2)js"},
        {R"js(t('split at the end', (a, b) => { var r = R(T(b), 1, T(b), 3); T(b).splitText(3); return r; }))js",
         R"js("cde",1,"cde",3)js"},
        {R"js(t('split, points of the parent', (a, b) => { var r = R(b, 0, b, 1), s = R(b, 1, b, 1); T(b).splitText(2); return [r, s]; }))js",
         R"js(#b,0,#b,2 | #b,2,#b,2)js"},
        {R"js(t('split without a parent', () => { var x = D.createTextNode('0123'), r = R(x, 1, x, 3); x.splitText(2); return r; }))js",
         R"js("01",1,"01",2)js"},
        {R"js(t('normalize', (a, b) => { b.append('1', '', '23'); var r = R(b.childNodes[1], 1, b.childNodes[3], 1), s = R(b, 1, b, 3), u = R(b, 2, b, 4); b.normalize(); return [r, s, u]; }))js",
         R"js("cdef123",5,"cdef123",6 | "cdef123",4,"cdef123",5 | "cdef123",5,#b,1)js"},
        {R"js(t('normalize an empty one', (a, b) => { b.prepend(''); var r = R(T(b), 0, b, 1); a.normalize(); return r; }))js",
         R"js(#b,0,#b,0)js"},
        {R"js(t('normalize a tree', (a, b) => { T(b).splitText(1); T(b).splitText(1); var r = R(a, 1, b.lastChild, 2); a.normalize(); return r; }))js",
         R"js(#a,1,"cdef",3)js"},
        {R"js(t('without a document', () => { var d = D.createElement('div'); d.innerHTML = '<u>12</u><s>34</s>'; var r = R(T(T(d)), 1, d, 2); T(d).remove(); return r; }))js",
         R"js(DIV,0,DIV,1)js"},
        {R"js(t('removed with the tree', (a, b, q) => { var r = R(a, 1, a, 2); var hh = h; a.remove(); return r; }))js",
         R"js(#h,0,#h,0)js"},
        {R"js(t('a range in a removed tree', (a, b) => { a.remove(); var r = R(T(b), 1, a, 3); b.remove(); return r; }))js",
         R"js(#a,1,#a,2)js"},
        {R"js(t('another document', (a, b) => { var d = D.implementation.createHTMLDocument(''), r = R(T(b), 1, T(b), 2); d.body.appendChild(a); var s = R(b, 0, b, 1); T(b).insertData(0, 'XX'); T(b).remove(); return [r, s, s.startContainer.ownerDocument === d]; }))js",
         R"js(#h,0,#h,0 | #b,0,#b,0 | true)js"},
        {R"js(t('shadow tree', (a, b, q) => { var s = q.attachShadow({ mode: 'open' }); s.innerHTML = '<u>12</u><s>34</s>'; var r = R(T(T(s)), 1, s, 2); q.remove(); var x = rg(r); T(s).remove(); return [x, r]; }))js",
         R"js("12",1,#document-fragment,2 | #document-fragment,0,#document-fragment,1)js"},
        {R"js(t('deleteContents in a text', (a, b) => { var r = R(T(b), 1, T(b), 3), s = R(T(b), 2, T(b), 4); r.deleteContents(); return [r, s, a.innerHTML]; }))js",
         R"js("cf",1,"cf",1 | "cf",1,"cf",2 | ab<b id="b">cf</b><i id="i"></i>gh)js"},
        {R"js(t('deleteContents over elements', (a, b, q) => { var r = R(T(b), 1, T(q), 2), s = R(a, 2, a, 3); r.deleteContents(); return [r, s, h.innerHTML]; }))js",
         R"js(#h,1,#h,1 | #a,2,#a,2 | <p id="a">ab<b id="b">c</b></p><p id="q">z</p>)js"},
        {R"js(t('deleteContents from an element', (a, b, q) => { var r = R(a, 1, a, 3); r.deleteContents(); return [r, a.innerHTML]; }))js",
         R"js(#a,1,#a,1 | abgh)js"},
        {R"js(t('deleteContents to an ancestor', (a, b, q) => { var r = R(T(b), 1, a, 3); r.deleteContents(); return [r, a.innerHTML]; }))js",
         R"js(#a,2,#a,2 | ab<b id="b">c</b>gh)js"},
        {R"js(t('extractContents', (a, b, q) => { var r = R(T(b), 1, T(q), 2), f = r.extractContents(), d = D.createElement('div'); d.append(f); return [r, h.innerHTML, d.innerHTML]; }))js",
         R"js(#h,1,#h,1 | <p id="a">ab<b id="b">c</b></p><p id="q">z</p> | <p id="a"><b id="b">def</b><i id="i"></i>gh</p><p id="q">xy</p>)js"},
        {R"js(t('extractContents in an element', (a, b, q) => { var r = R(a, 0, a, 2), f = r.extractContents(); return [r, a.innerHTML, f.childNodes.length]; }))js",
         R"js(#a,0,#a,0 | <i id="i"></i>gh | 2)js"},
        {R"js(t('insertNode in a text', (a, b) => { var r = R(T(b), 1, T(b), 3); r.insertNode(D.createElement('u')); return [r, b.innerHTML, b.childNodes.length]; }))js",
         R"js("c",1,"def",2 | c<u></u>def | 3)js"},
        {R"js(t('insertNode, collapsed', (a, b) => { var r = R(T(b), 1, T(b), 1); r.insertNode(D.createElement('u')); return [r, b.innerHTML, b.childNodes.length]; }))js",
         R"js("c",1,#b,2 | c<u></u>def | 3)js"},
        {R"js(t('insertNode at the end of a text', (a, b) => { var r = R(T(b), 4, T(b), 4); r.insertNode(D.createElement('u')); return [r, b.innerHTML, b.childNodes.length]; }))js",
         R"js("cdef",4,#b,2 | cdef<u></u> | 3)js"},
        {R"js(t('insertNode at the start of a text', (a, b) => { var r = R(T(b), 0, T(b), 2); r.insertNode(D.createElement('u')); return [r, b.innerHTML, b.childNodes.length]; }))js",
         R"js("",0,"cdef",2 | <u></u>cdef | 3)js"},
        {R"js(t('insertNode in an element', (a, b) => { var r = R(a, 1, a, 1), s = R(a, 1, a, 3); r.insertNode(D.createElement('u')); return [r, s, a.innerHTML]; }))js",
         R"js(#a,1,#a,2 | #a,1,#a,4 | ab<u></u><b id="b">cdef</b><i id="i"></i>gh)js"},
        {R"js(t('insertNode, a fragment', (a, b) => { var f = D.createDocumentFragment(); f.append('1', '2'); var r = R(a, 1, a, 1); r.insertNode(f); return [r, a.innerHTML]; }))js",
         R"js(#a,1,#a,3 | ab12<b id="b">cdef</b><i id="i"></i>gh)js"},
        {R"js(t('insertNode, its own child', (a, b) => { var r = R(a, 1, a, 3); r.insertNode(b); return [r, a.innerHTML]; }))js",
         R"js(#a,1,#a,3 | ab<b id="b">cdef</b><i id="i"></i>gh)js"},
        {R"js(t('insertNode in a comment', (a, b) => { var c = D.createComment('12'); a.append(c); var r = R(c, 1, c, 1); r.insertNode(D.createElement('u')); return r; }))js",
         R"js(HierarchyRequestError)js"},
        {R"js(t('insertNode in its own text', (a, b) => { var r = R(T(b), 1, T(b), 1); r.insertNode(T(b)); return r; }))js",
         R"js(HierarchyRequestError)js"},
        {R"js(t('surroundContents', (a, b) => { var r = R(T(b), 1, T(b), 3); r.surroundContents(D.createElement('u')); return [r, b.innerHTML]; }))js",
         R"js(#b,1,#b,2 | c<u>de</u>f)js"},
        {R"js(t('cloneRange', (a, b) => { var r = R(T(b), 1, T(b), 3), c = r.cloneRange(); r.collapse(true); T(b).insertData(0, '12'); return [r, c]; }))js",
         R"js("12cdef",3,"12cdef",3 | "12cdef",3,"12cdef",5)js"},
        {R"js(t('StaticRange', (a, b) => { var s = new StaticRange({ startContainer: T(b), startOffset: 1, endContainer: T(b), endOffset: 3 }); T(b).data = 'q'; return [s, s.collapsed, s instanceof AbstractRange]; }))js",
         R"js("q",1,"q",3 | false | true)js"},
        {R"js(t('a new one', () => { var r = new Range(), d = D.implementation.createHTMLDocument('').createRange(); return [r, d.startContainer === D, d.startContainer.nodeName]; }))js",
         R"js(#document,0,#document,0 | false | #document)js"},
        {R"js(t('own properties', (a) => { var r = R(a, 1, a, 2); return [Object.keys(r).length, typeof Object.getOwnPropertyDescriptor(AbstractRange.prototype, 'startContainer').get, JSON.stringify(r)]; }))js",
         R"js(0 | function | {})js"},
        {R"js(t('read only', (a) => { var r = R(a, 1, a, 2); r.startOffset = 0; return r; }))js",
         R"js(#a,1,#a,2)js"},
        {R"js(t('selection, insert', (a, b) => { S.setBaseAndExtent(T(b), 1, T(b), 3); T(b).insertData(0, 'XX'); return [sel(), S.toString()]; }))js",
         R"js(1,"XXcdef",3,"XXcdef",5,Range | de)js"},
        {R"js(t('selection, backwards', (a, b) => { S.setBaseAndExtent(T(b), 3, T(b), 1); T(b).insertData(0, 'XX'); return [sel(), S.toString()]; }))js",
         R"js(1,"XXcdef",5,"XXcdef",3,Range | de)js"},
        {R"js(t('selection, remove', (a, b) => { S.setBaseAndExtent(T(b), 3, T(b), 1); b.remove(); return sel(); }))js",
         R"js(1,#a,1,#a,1,Caret)js"},
        {R"js(t('selection, its range', (a, b) => { S.setBaseAndExtent(T(b), 1, T(b), 3); var r = S.getRangeAt(0); T(b).insertData(0, 'XX'); r.setStart(T(b), 0); return [r, sel(), S.getRangeAt(0) === r]; }))js",
         R"js("XXcdef",0,"XXcdef",5 | 1,"XXcdef",0,"XXcdef",5,Range | true)js"},
        {R"js(t('selection, a range of the page', (a, b) => { var r = R(T(b), 1, T(b), 3); S.removeAllRanges(); S.addRange(r); T(b).deleteData(0, 1); return [sel(), S.getRangeAt(0) === r]; }))js",
         R"js(1,"def",0,"def",2,Range | true)js"},
        {R"js(t('selection, split', (a, b) => { S.setBaseAndExtent(T(b), 3, T(b), 1); T(b).splitText(2); return sel(); }))js",
         R"js(1,"ef",1,"cd",1,Range)js"},
        {R"js(t('selection, collapse', (a, b) => { S.collapse(T(b), 2); T(b).insertData(0, 'XX'); return sel(); }))js",
         R"js(1,"XXcdef",4,"XXcdef",4,Caret)js"},
        {R"js(t('selection, selectAllChildren', (a, b) => { S.selectAllChildren(a); a.append('1'); a.prepend('0'); return sel(); }))js",
         R"js(1,#a,0,#a,5,Range)js"},
        {R"js(t('selection, extend', (a, b) => { S.collapse(T(b), 2); S.extend(T(a), 1); T(b).insertData(0, 'XX'); T(a).insertData(0, 'Y'); return sel(); }))js",
         R"js(1,"XXcdef",4,"Yab",2,Range)js"},
        {R"js(t('selection, collapseToEnd', (a, b) => { S.setBaseAndExtent(T(b), 3, T(b), 1); S.collapseToEnd(); T(b).insertData(0, 'XX'); return sel(); }))js",
         R"js(1,"XXcdef",5,"XXcdef",5,Caret)js"},
        {R"js(t('selection, deleteFromDocument', (a, b) => { S.setBaseAndExtent(T(b), 3, T(b), 1); S.deleteFromDocument(); return [sel(), b.innerHTML]; }))js",
         R"js(1,"cf",1,"cf",1,Caret | cf)js"},
        {R"js(t('selection, innerHTML of the page', (a, b) => { S.setBaseAndExtent(T(b), 3, T(b), 1); h.innerHTML = ''; return sel(); }))js",
         R"js(1,#h,0,#h,0,Caret)js"},
    };
    for (const auto& [change, want] : cases) {
        const bool same = p.expect(change, want);
        CHECK(same);
        if (!same) std::fprintf(stderr, "  %s\n", change);
    }
}

// The parser adds text and nodes, and moves some, while ranges of earlier scripts are there. Chromium's parser leaves the ranges
// in the elements that it moves out of misnested formatting; by the standard (HTML 13.2.6.4.7) these are removed and inserted
void test_parser() {
    const std::string markup = R"js(<script>
var out = [];
var D = document;
var L = [];
function nm(n) { return !n ? 'null' : n.id ? '#' + n.id : n.nodeType === 1 ? n.tagName : n.nodeType === 3 ? '"' + n.data + '"' : n.nodeName; }
function keep(name, a, i, b, j) { D.currentScript.remove(); var r = D.createRange(); r.setStart(a, i); r.setEnd(b, j); L.push([name, r]); }
function $(id) { return D.getElementById(id); }
</script><div id=h>
<p id=p1>one<script>keep('longer text', $('p1').firstChild, 1, $('p1').firstChild, 3)</script>two</p>
<p id=p2>1<script>keep('more children', $('p2'), 0, $('p2'), 1)</script><i>2</i>3</p>
<div id=d1><a id=a1>1<p id=q1>23<script>keep('misnested, text', $('q1').firstChild, 1, $('q1').firstChild, 2)</script>4</a>5</p></div>
<div id=d2><a id=a2>1<p id=q2>23<script>keep('misnested, over its elements', $('a2').firstChild, 1, $('q2'), 1)</script>4</a>5</p></div>
<div id=d3><a id=a3>1<p id=q3>23<script>keep('misnested, around', $('d3'), 0, $('d3'), 1)</script>4</a>5</p></div>
<div id=d4><b id=a4>1<p id=q4>2<b>3</b><script>keep('misnested, in the children that move', $('q4'), 1, $('q4').childNodes[1].firstChild, 1)</script>4</b>5</p></div>
<div id=d5>0<table id=t5><script>keep('before a table', $('d5'), 1, $('d5'), 2)</script><i>1</i>2<tr><td>3</table></div>
<div id=d6>0<table id=t6><script>keep('text before a table', $('d6').firstChild, 1, $('d6').firstChild, 1)</script>12<tr><td>3</table></div>
<p id=p7>ab<script>keep('document.write', $('p7').firstChild, 1, $('p7').firstChild, 2); document.write('cd<u>e</u>')</script>fg</p>
<p id=p8>abc<script>D.currentScript.remove(); getSelection().setBaseAndExtent($('p8').firstChild, 2, $('p8').firstChild, 1)</script>def</p>
</div><script>
for (var [n, r] of L) out.push(n + ': ' + nm(r.startContainer) + ',' + r.startOffset + ',' + nm(r.endContainer) + ',' + r.endOffset);
var S = getSelection(); out.push('selection: ' + nm(S.anchorNode) + ',' + S.anchorOffset + ',' + S.focusOffset + ',' + S);
</script>)js";
    const char* want = R"(longer text: "onetwo",1,"onetwo",3
more children: #p2,0,#p2,1
misnested, text: #a1,1,#a1,1
misnested, over its elements: "1",1,#a2,1
misnested, around: #d3,0,#d3,1
misnested, in the children that move: #a4,1,#a4,1
before a table: #d5,1,#d5,4
text before a table: "012",1,"012",1
document.write: "abcd",1,"abcd",2
selection: "abcdef",2,1,b)";
    Page p(markup);
    CHECK(p.expect("out.join('\\n')", want));

    std::string escaped;
    for (const char c : markup) escaped += c == '"' ? "&quot;" : c == '&' ? "&amp;" : std::string(1, c);
    Page f("<iframe srcdoc=\"" + escaped + "\"></iframe>");
    for (int i = 0; i < 5; ++i) f.b.update();
    CHECK(f.expect("frames[0].out.join('\\n')", want));
}

// A range keeps its tree, but nothing keeps a range
void test_lifetime() {
    Page p("<div id=h><b>text</b></div>");
    const auto collect = [&] { CHECK(p.b.js_engine().runtimes_are_separate()); };
    const auto points = [&] {
        size_t n = 0;
        for (const auto& kv : p.b.document()->_live_points) n += kv.first != nullptr;
        return n;
    };
    collect();
    const size_t before = points();
    p.eval("(() => { for (let i = 0; i < 500; i++) { const d = h.appendChild(document.createElement('i')), r = document.createRange(); r.selectNode(d); r.setEnd(h, 0); } })()");
    p.eval("(() => { const d = document.createElement('div'); d.innerHTML = '<b>text</b>'; globalThis.r = document.createRange(); r.setStart(d.firstChild.firstChild, 1); r.setEnd(d, 1); })()");
    p.eval("0");
    collect();
    CHECK(points() <= before + 3); // those of r, and what the last call may have left
    const size_t with_tree = p.b.document()->node_count();
    CHECK(p.expect("r.startContainer.data + r.startOffset + r.endContainer.tagName + r.endOffset + r.endContainer.innerHTML", "text1DIV1<b>text</b>"));
    p.eval("r.startContainer.parentNode.remove(); 0");
    collect();
    CHECK(p.expect("r.startContainer.tagName + r.startOffset + r.startContainer.childNodes.length", "DIV00"));
    p.eval("r = null; 0");
    p.eval("0");
    collect();
    CHECK(points() <= before + 1);
    CHECK(p.b.document()->node_count() < with_tree);
}

// What the user selected goes with the changes that scripts make
void test_user_selection() {
    Page p("<div id=e contenteditable style='font: 20px monospace'>a one two</div><p id=t style='font: 20px monospace; margin: 0'>\u00e4bc def</p>");
    const auto text = [&] {
        p.b.update();
        return p.b.selected_text();
    };
    p.b.click_at(2, 8);
    p.key(KeyCode::Home);
    for (int i = 0; i < 2; ++i) p.key(KeyCode::Right);
    for (int i = 0; i < 3; ++i) p.key(KeyCode::Right, false, true);
    CHECK(text() == "one");
    p.eval("var n = e.firstChild; n.insertData(0, '\\u00e4\\u{1F600} '); 0");
    CHECK(text() == "one" && p.expect("getSelection().toString() + getSelection().anchorOffset", "one6"));
    p.eval("n.splitText(7); 0");
    CHECK(text() == "one");
    p.eval("e.normalize(); e.prepend(document.createElement('br'), 'new '); 0");
    CHECK(text() == "one" && !p.b.selection_highlight_rects().empty());
    p.type("1");
    CHECK(p.expect("e.textContent", "new \u00e4\U0001F600 a 1 two"));
    p.eval("n.insertData(0, '...'); 0");
    p.type("2");
    CHECK(p.expect("e.textContent", "new ...\u00e4\U0001F600 a 12 two"));
    p.key(KeyCode::CharA, true);
    p.eval("n.remove(); 0");
    CHECK(text() == "new"); // the space at the end of a line is not there

    // With the mouse, in text that nobody can edit
    const Rect box = p.b.layout_root()->find_box(p.b.document()->get_element_by_id("t"))->border_box;
    const int y = static_cast<int>(box.y + box.h / 2);
    p.mouse(EventType::MouseDown, 1, y, 1);
    p.mouse(EventType::MouseMove, 20, y, 1);
    p.mouse(EventType::MouseMove, 36, y, 1);
    p.mouse(EventType::MouseUp, 36, y, 0);
    CHECK(text() == "\u00e4bc");
    p.eval("t.before(document.createElement('hr')); t.firstChild.deleteData(0, 1); t.append('!'); 0");
    CHECK(text() == "bc");
    p.eval("t.textContent = 'other'; 0");
    CHECK(text().empty() && p.expect("getSelection().anchorNode.id + getSelection().anchorOffset", "t0"));
}

// The editing of the user moves the ranges of scripts
void test_editing() {
    Page p("<div id=e contenteditable style='font: 20px monospace'>one two</div>");
    p.b.click_at(2, 8);
    p.key(KeyCode::Home);
    p.eval("var r = document.createRange(); r.setStart(e.firstChild, 4); r.setEnd(e.firstChild, 7); 0");
    p.type("a ");
    CHECK(p.expect("r.toString() + r.startOffset", "two6"));
    p.key(KeyCode::Backspace);
    CHECK(p.expect("r.toString() + r.startOffset", "two5"));
    p.key(KeyCode::Delete);
    CHECK(p.expect("r.toString() + r.startOffset", "two4"));
}

} // namespace

void run_range_tests() {
    test_changes();
    test_parser();
    test_lifetime();
    test_user_selection();
    test_editing();
}
