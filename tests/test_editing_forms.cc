// Deterministic unit tests for contenteditable editing, multi-node selection,
// HTML Drag-and-Drop, <datalist>, and <input type="color|date|time">.
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"
#include "platform/platform.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

void record_test_result(bool ok, const char* file, int line, const char* expr);
void run_editing_forms_tests();

namespace {

#define CHECK(cond) record_test_result((cond), __FILE__, __LINE__, #cond)

using namespace brwsr;

void send_key(Browser& b, KeyCode key, bool ctrl = false, bool shift = false, bool alt = false) {
    InputEvent kd{};
    kd.type = EventType::KeyDown;
    kd.key = key;
    kd.shift = shift;
    kd.alt = alt;
    // With the arrows and deletions ctrl means by words, with Home and End to the ends of the text
    if (key == KeyCode::Left || key == KeyCode::Right || key == KeyCode::Backspace || key == KeyCode::Delete) {
#ifdef __APPLE__
        kd.alt = kd.alt || ctrl;
#else
        kd.ctrl = ctrl;
#endif
    } else if (key == KeyCode::Home || key == KeyCode::End) {
        kd.ctrl = ctrl;
    } else {
        kd.set_primary(ctrl);
    }
    b.handle_event(kd);
    InputEvent ku = kd;
    ku.type = EventType::KeyUp;
    b.handle_event(ku);
}

void send_text(Browser& b, std::string_view text) {
    InputEvent ti{};
    ti.type = EventType::TextInput;
    ti.text.assign(text.data(), text.size());
    b.handle_event(ti);
}

void send_mouse(Browser& b, EventType type, int x, int y, int button = 0, uint32_t buttons = 0,
                bool shift = false, uint64_t ts = 0) {
    InputEvent ev{};
    ev.type = type;
    ev.x = x;
    ev.y = y;
    ev.button = button;
    ev.buttons_mask = buttons;
    ev.shift = shift;
    ev.timestamp_ms = ts;
    b.handle_event(ev);
}

bool box_center(const Browser& b, const char* id, int& cx, int& cy, Rect* out_bb = nullptr) {
    if (!b.document() || !b.layout_root()) return false;
    const Node* n = b.document()->get_element_by_id(id);
    if (!n) return false;
    const LayoutBox* box = b.layout_root()->find_box(n);
    if (!box || box->border_box.empty()) return false;
    if (out_bb) *out_bb = box->border_box;
    cx = static_cast<int>(std::round(box->border_box.x + box->border_box.w * 0.5f));
    cy = static_cast<int>(std::round(box->border_box.y + box->border_box.h * 0.5f));
    return true;
}

void test_contenteditable_interactive_editing() {
    Browser b(800, 600, true);
    const std::string html = R"HTML(<!doctype html>
<html><head><style>
  body { margin: 0; padding: 16px; font-family: sans-serif; font-size: 16px; }
  #ed { width: 400px; min-height: 40px; padding: 4px; border: 1px solid #333; }
  #ed-p { width: 400px; padding: 4px; border: 1px solid #333; margin-top: 8px; }
  #ed-plain { width: 400px; padding: 4px; border: 1px solid #333; margin-top: 8px; }
  #outside { margin-top: 8px; }
</style></head><body>
  <div id="ed" contenteditable="true">Hello World</div>
  <div id="ed-p" contenteditable="true"><p id="p1">FirstLine</p></div>
  <div id="ed-plain" contenteditable="plaintext-only">Plain</div>
  <div id="outside">Outside</div>
  <script>
    window.__evLog = [];
    window.__cancelNext = false;
    const ed = document.getElementById('ed');
    ed.addEventListener('beforeinput', e => {
      window.__evLog.push('bi:' + e.inputType + ':' + (e.data === null ? 'null' : e.data));
      if (window.__cancelNext) {
        e.preventDefault();
        window.__cancelNext = false;
      }
    });
    ed.addEventListener('input', e => {
      window.__evLog.push('in:' + e.inputType + ':' + (e.data === null ? 'null' : e.data));
    });
  </script>
</body></html>)HTML";
    CHECK(b.load_html(html, Url::parse("https://example.test/ce")));
    b.update();

    Rect ed_bb{};
    int cx = 0, cy = 0;
    CHECK(box_center(b, "ed", cx, cy, &ed_bb));

    // Click near the left edge of #ed to place caret at offset 0
    b.click_at(static_cast<int>(ed_bb.x + 2.0f), cy);
    b.update();
    CHECK(b.focused_node() == b.document()->get_element_by_id("ed"));

    // Active caret must be computed & emitted into DisplayList
    Rect caret0{};
    CHECK(b.contenteditable_caret_rect(caret0));
    CHECK(caret0.w >= 1.0f && caret0.h >= 10.0f);
    bool found_caret_cmd = false;
    for (const DrawCmd& cmd : b.display_list().cmds) {
        if (cmd.op == DrawOp::FillRect && std::fabs(cmd.rect.x - caret0.x) < 0.5f &&
            std::fabs(cmd.rect.y - caret0.y) < 0.5f && std::fabs(cmd.rect.w - caret0.w) < 0.5f) {
            found_caret_cmd = true;
            break;
        }
    }
    CHECK(found_caret_cmd);

    // Move right 5 chars ("Hello") and type "!"
    for (int i = 0; i < 5; ++i) send_key(b, KeyCode::Right);
    send_text(b, "!");
    b.update();
    std::string res;
    CHECK(b.js_engine().eval("document.getElementById('ed').textContent", &res) && res == "Hello! World");
    CHECK(b.js_engine().eval("window.__evLog.join('|')", &res) &&
          res == "bi:insertText:!|in:insertText:!");

    // Cancel beforeinput via preventDefault() -> no DOM edit and no input event
    CHECK(b.js_engine().eval("window.__evLog = []; window.__cancelNext = true; 'ok'", &res));
    send_text(b, "X");
    b.update();
    CHECK(b.js_engine().eval("document.getElementById('ed').textContent", &res) && res == "Hello! World");
    CHECK(b.js_engine().eval("window.__evLog.join('|')", &res) && res == "bi:insertText:X");

    // Backspace deletes '!' and Delete removes the space after "Hello"
    CHECK(b.js_engine().eval("window.__evLog = []; 'ok'", &res));
    send_key(b, KeyCode::Backspace);
    send_key(b, KeyCode::Delete);
    b.update();
    CHECK(b.js_engine().eval("document.getElementById('ed').textContent", &res) && res == "HelloWorld");
    CHECK(b.js_engine().eval("window.__evLog.join('|')", &res) &&
          res == "bi:deleteContentBackward:null|in:deleteContentBackward:null|bi:deleteContentForward:null|in:deleteContentForward:null");

    // Caret navigation: Home, Shift+Right x5 -> selects "Hello", verify JS Selection sync
    send_key(b, KeyCode::Home);
    for (int i = 0; i < 5; ++i) send_key(b, KeyCode::Right, false, true);
    b.update();
    CHECK(b.selected_text() == "Hello");
    CHECK(b.js_engine().eval("window.getSelection().toString()", &res) && res == "Hello");
    CHECK(!b.selection_highlight_rects().empty());

    // Ctrl+C copies selected text, End moves to end, Ctrl+V pastes it
    send_key(b, KeyCode::CharC, true);
    CHECK(PlatformWindow::get_clipboard_text() == "Hello");
    send_key(b, KeyCode::End);
    send_key(b, KeyCode::CharV, true);
    b.update();
    CHECK(b.js_engine().eval("document.getElementById('ed').textContent", &res) && res == "HelloWorldHello");

    // Ctrl+A selects all inside #ed (not #outside), Ctrl+X cuts it cleanly
    send_key(b, KeyCode::CharA, true);
    b.update();
    CHECK(b.selected_text() == "HelloWorldHello");
    send_key(b, KeyCode::CharX, true);
    b.update();
    CHECK(PlatformWindow::get_clipboard_text() == "HelloWorldHello");
    CHECK(b.js_engine().eval("document.getElementById('ed').textContent", &res) && res.empty());
    CHECK(b.js_engine().eval("document.getElementById('outside').textContent", &res) && res == "Outside");

    // Type "Line1" + Enter + "Line2" inside contenteditable="true" -> inserts <br> and lowers caret Y
    send_text(b, "Line1");
    b.update();
    Rect caret_l1{};
    CHECK(b.contenteditable_caret_rect(caret_l1));
    send_key(b, KeyCode::Return);
    b.update();
    Rect caret_l2{};
    CHECK(b.contenteditable_caret_rect(caret_l2));
    CHECK(caret_l2.y > caret_l1.y + 4.0f);
    send_text(b, "Line2");
    b.update();
    CHECK(b.js_engine().eval("document.getElementById('ed').innerHTML", &res) && res == "Line1<br>Line2");

    // Backspace across <br> merges lines back
    send_key(b, KeyCode::Home);
    send_key(b, KeyCode::Backspace);
    b.update();
    CHECK(b.js_engine().eval("document.getElementById('ed').innerHTML", &res) && res == "Line1Line2");

    // Enter inside <p> inside contenteditable="true" splits paragraph into two <p> elements
    int pcx = 0, pcy = 0;
    Rect pbb{};
    CHECK(box_center(b, "ed-p", pcx, pcy, &pbb));
    b.click_at(static_cast<int>(pbb.x + 2.0f), pcy);
    b.update();
    for (int i = 0; i < 5; ++i) send_key(b, KeyCode::Right); // between "First" and "Line"
    send_key(b, KeyCode::Return);
    b.update();
    CHECK(b.js_engine().eval("document.querySelectorAll('#ed-p p').length", &res) && res == "2");
    CHECK(b.js_engine().eval("document.querySelectorAll('#ed-p p')[0].textContent + '|' + document.querySelectorAll('#ed-p p')[1].textContent", &res) &&
          res == "First|Line");

    // contenteditable="plaintext-only": Enter inserts real '\n' into textContent
    int plx = 0, ply = 0;
    Rect plbb{};
    CHECK(box_center(b, "ed-plain", plx, ply, &plbb));
    b.click_at(static_cast<int>(plbb.x + plbb.w - 4.0f), ply);
    b.update();
    send_key(b, KeyCode::End);
    send_key(b, KeyCode::Return);
    send_text(b, "Text");
    b.update();
    CHECK(b.js_engine().eval("document.getElementById('ed-plain').textContent", &res) && res == "Plain\nText");
}

void test_multinode_text_selection_and_highlights() {
    Browser b(800, 600, true);
    const std::string html = R"HTML(<!doctype html>
<html><head><style>
  body { margin: 0; padding: 20px; font-family: sans-serif; font-size: 16px; }
  p { margin: 0; }
</style></head><body>
  <p id="para"><span id="s1">Alpha </span><b id="s2">Beta </b><span id="s3">Gamma</span></p>
  <script>
    window.__selChanges = 0;
    document.addEventListener('selectionchange', () => { window.__selChanges++; });
  </script>
</body></html>)HTML";
    CHECK(b.load_html(html, Url::parse("https://example.test/sel")));
    b.update();

    Rect pbb{};
    int pcx = 0, pcy = 0;
    CHECK(box_center(b, "para", pcx, pcy, &pbb));
    const int y = static_cast<int>(std::round(pbb.y + pbb.h * 0.5f));
    const int x_start = static_cast<int>(std::round(pbb.x + 12.0f)); // inside "Alpha "
    const int x_end = static_cast<int>(std::round(pbb.x + 300.0f));  // past "Gamma"

    // Drag left-to-right across s1 -> s2 -> s3
    send_mouse(b, EventType::MouseDown, x_start, y, 0, 1, false, 100);
    send_mouse(b, EventType::MouseMove, x_end, y, 0, 1, false, 120);
    send_mouse(b, EventType::MouseUp, x_end, y, 0, 0, false, 140);
    b.update();

    const std::string sel = b.selected_text();
    CHECK(sel.find("Beta ") != std::string::npos);
    CHECK(sel.find("Gamma") != std::string::npos);

    // JS Selection / Range sync & selectionchange event
    std::string res;
    CHECK(b.js_engine().eval("window.getSelection().rangeCount", &res) && res == "1");
    CHECK(b.js_engine().eval("window.getSelection().toString()", &res) && res == sel);
    CHECK(b.js_engine().eval(
        "window.getSelection().getRangeAt(0).startContainer === document.getElementById('s1').firstChild && "
        "window.getSelection().getRangeAt(0).endContainer === document.getElementById('s3').firstChild", &res) &&
        res == "true");
    CHECK(b.js_engine().eval("window.__selChanges > 0", &res) && res == "true");

    // Visual selection highlight rectangles present in both Browser state and DisplayList
    CHECK(b.selection_highlight_rects().size() >= 2);
    int hl_cmds = 0;
    for (const DrawCmd& cmd : b.display_list().cmds) {
        if (cmd.op == DrawOp::FillRect && cmd.color.r == 59 && cmd.color.g == 130 &&
            cmd.color.b == 246 && cmd.color.a == 95 && cmd.rect.w > 1.0f && cmd.rect.h > 8.0f) {
            ++hl_cmds;
        }
    }
    CHECK(hl_cmds >= 2);

    // Ctrl+C copies the multi-node selection to clipboard
    PlatformWindow::set_clipboard_text("");
    send_key(b, KeyCode::CharC, true);
    CHECK(PlatformWindow::get_clipboard_text() == sel);

    // Reverse drag (right-to-left) still returns document-order text while tracking anchor/focus nodes
    send_mouse(b, EventType::MouseDown, x_end, y, 0, 1, false, 600);
    send_mouse(b, EventType::MouseMove, x_start, y, 0, 1, false, 620);
    send_mouse(b, EventType::MouseUp, x_start, y, 0, 0, false, 640);
    b.update();
    CHECK(b.selected_text() == sel);
    CHECK(b.js_engine().eval("window.getSelection().toString()", &res) && res == sel);
    CHECK(b.js_engine().eval(
        "window.getSelection().anchorNode === document.getElementById('s3').firstChild && "
        "window.getSelection().focusNode === document.getElementById('s1').firstChild", &res) &&
        res == "true");
}

void test_html_drag_and_drop() {
    Browser b(800, 600, true);
    const std::string html = R"HTML(<!doctype html>
<html><head><style>
  body { margin: 0; padding: 20px; font-family: sans-serif; }
  #src { width: 120px; height: 40px; background: #3b82f6; color: #fff; }
  #zone-ok { width: 140px; height: 50px; margin-top: 20px; background: #10b981; }
  #zone-no { width: 140px; height: 50px; margin-top: 20px; background: #ef4444; }
  #lnk { display: block; margin-top: 20px; width: 120px; height: 24px; }
</style></head><body>
  <div id="src" draggable="true">Drag Me</div>
  <div id="zone-ok">Accept Drop</div>
  <div id="zone-no">Reject Drop</div>
  <a id="lnk" href="https://example.test/page">Drag Link</a>
  <script>
    window.__log = [];
    window.__dropped = '';
    const src = document.getElementById('src');
    const ok = document.getElementById('zone-ok');
    const no = document.getElementById('zone-no');
    const lnk = document.getElementById('lnk');

    src.addEventListener('dragstart', e => {
      window.__log.push('dragstart');
      e.dataTransfer.effectAllowed = 'copyMove';
      e.dataTransfer.setData('text/plain', 'payload-42');
      e.dataTransfer.setData('application/x-id', 'item-7');
    });
    src.addEventListener('dragend', e => {
      window.__log.push('dragend:' + e.dataTransfer.dropEffect);
    });

    ok.addEventListener('dragenter', e => { window.__log.push('ok:enter'); });
    ok.addEventListener('dragleave', e => { window.__log.push('ok:leave'); });
    ok.addEventListener('dragover', e => {
      e.preventDefault();
      e.dataTransfer.dropEffect = 'copy';
      if (window.__log[window.__log.length - 1] !== 'ok:over') {
        window.__log.push('ok:over');
      }
      window.__overTypes = e.dataTransfer.types.join(',');
      window.__overEffectAllowed = e.dataTransfer.effectAllowed;
    });
    ok.addEventListener('drop', e => {
      e.preventDefault();
      window.__log.push('ok:drop');
      window.__dropped = e.dataTransfer.getData('text/plain') + '|' + e.dataTransfer.getData('application/x-id');
      window.__dropUri = e.dataTransfer.getData('text/uri-list');
    });

    no.addEventListener('dragenter', e => { window.__log.push('no:enter'); });
    no.addEventListener('dragleave', e => { window.__log.push('no:leave'); });
    no.addEventListener('dragover', e => {
      // Intentionally NOT calling preventDefault()
      if (window.__log[window.__log.length - 1] !== 'no:over') {
        window.__log.push('no:over');
      }
    });
    no.addEventListener('drop', e => { window.__log.push('no:drop'); });
  </script>
</body></html>)HTML";
    CHECK(b.load_html(html, Url::parse("https://example.test/dnd")));
    b.update();

    int sx = 0, sy = 0, okx = 0, oky = 0, nox = 0, noy = 0, lx = 0, ly = 0;
    CHECK(box_center(b, "src", sx, sy));
    CHECK(box_center(b, "zone-ok", okx, oky));
    CHECK(box_center(b, "zone-no", nox, noy));
    CHECK(box_center(b, "lnk", lx, ly));

    // 1. Accepted drop: mousedown -> sub-threshold move (no dragstart) -> threshold move -> zone-ok -> zone-no -> zone-ok -> drop -> dragend
    send_mouse(b, EventType::MouseDown, sx, sy, 0, 1);
    send_mouse(b, EventType::MouseMove, sx + 2, sy + 2, 0, 1);
    std::string res;
    CHECK(b.js_engine().eval("window.__log.length", &res) && res == "0");

    send_mouse(b, EventType::MouseMove, sx + 10, sy + 10, 0, 1);
    send_mouse(b, EventType::MouseMove, okx, oky, 0, 1);
    send_mouse(b, EventType::MouseMove, nox, noy, 0, 1);
    send_mouse(b, EventType::MouseMove, okx, oky, 0, 1);
    send_mouse(b, EventType::MouseUp, okx, oky, 0, 0);

    CHECK(b.js_engine().eval("window.__dropped", &res) && res == "payload-42|item-7");
    CHECK(b.js_engine().eval("window.__overTypes", &res) &&
          res.find("text/plain") != std::string::npos && res.find("application/x-id") != std::string::npos);
    CHECK(b.js_engine().eval("window.__overEffectAllowed", &res) && res == "copyMove");
    CHECK(b.js_engine().eval("window.__log.join(',')", &res) &&
          res == "dragstart,ok:enter,ok:over,no:enter,ok:leave,no:over,ok:enter,no:leave,ok:over,ok:drop,dragend:copy");

    // 2. Rejected drop on #zone-no: drop must NOT fire, dragend MUST fire
    CHECK(b.js_engine().eval("window.__log = []; window.__dropped = ''; 'ok'", &res));
    send_mouse(b, EventType::MouseDown, sx, sy, 0, 1);
    send_mouse(b, EventType::MouseMove, nox, noy, 0, 1);
    send_mouse(b, EventType::MouseUp, nox, noy, 0, 0);
    CHECK(b.js_engine().eval("window.__log.join(',')", &res) &&
          res == "dragstart,no:enter,no:over,dragend:none");

    // 3. Native <a href> drag automatically populates text/uri-list & text/plain
    CHECK(b.js_engine().eval("window.__log = []; window.__dropped = ''; window.__dropUri = ''; 'ok'", &res));
    send_mouse(b, EventType::MouseDown, lx, ly, 0, 1);
    send_mouse(b, EventType::MouseMove, okx, oky, 0, 1);
    send_mouse(b, EventType::MouseUp, okx, oky, 0, 0);
    CHECK(b.js_engine().eval("window.__dropUri", &res) && res == "https://example.test/page");
    CHECK(b.js_engine().eval("window.__dropped", &res) && res == "https://example.test/page|");
}

void test_datalist_interactive_dropdown() {
    Browser b(800, 600, true);
    const std::string html = R"HTML(<!doctype html>
<html><head><style>
  body { margin: 0; padding: 20px; font-family: sans-serif; }
  input { width: 180px; }
</style></head><body>
  <input id="fruit" list="fruits" type="text">
  <datalist id="fruits">
    <option value="Apple"></option>
    <option value="Apricot" label="Stone fruit"></option>
    <option value="Banana"></option>
  </datalist>
  <script>
    window.__dlEvents = [];
    const f = document.getElementById('fruit');
    f.addEventListener('input', () => window.__dlEvents.push('input:' + f.value));
    f.addEventListener('change', () => window.__dlEvents.push('change:' + f.value));
  </script>
</body></html>)HTML";
    CHECK(b.load_html(html, Url::parse("https://example.test/datalist")));
    b.update();

    // HTMLInputElement.list links to <datalist> and <datalist> does not render inline
    std::string res;
    CHECK(b.js_engine().eval("document.getElementById('fruit').list === document.getElementById('fruits')", &res) &&
          res == "true");
    CHECK(b.layout_root()->find_box(b.document()->get_element_by_id("fruits")) == nullptr);

    // Click input -> opens <datalist> dropdown with all 3 suggestions
    int ix = 0, iy = 0;
    Rect ibb{};
    CHECK(box_center(b, "fruit", ix, iy, &ibb));
    b.click_at(ix, iy);
    b.update();
    CHECK(b.open_datalist_node() == b.document()->get_element_by_id("fruit"));
    CHECK(b.has_interactive_overlay());

    // Type "ap" -> filters dropdown to Apple & Apricot (excludes Banana)
    send_text(b, "ap");
    b.update();
    std::vector<DrawCmd> ov;
    b.copy_overlay_cmds(ov);
    bool has_apple = false, has_apricot = false, has_banana = false;
    for (const DrawCmd& cmd : ov) {
        if (cmd.op == DrawOp::Text) {
            if (cmd.text.find("Apple") != std::string::npos) has_apple = true;
            if (cmd.text.find("Apricot") != std::string::npos) has_apricot = true;
            if (cmd.text.find("Banana") != std::string::npos) has_banana = true;
        }
    }
    CHECK(has_apple && has_apricot && !has_banana);

    // ArrowDown twice -> highlights "Apricot", Enter selects it and fires input + change
    CHECK(b.js_engine().eval("window.__dlEvents = []; 'ok'", &res));
    send_key(b, KeyCode::Down);
    send_key(b, KeyCode::Down);
    send_key(b, KeyCode::Return);
    b.update();
    CHECK(b.open_datalist_node() == nullptr);
    CHECK(b.document()->get_element_by_id("fruit")->get_control_value() == "Apricot");
    CHECK(b.js_engine().eval("window.__dlEvents.join('|')", &res) &&
          res == "input:Apricot|change:Apricot");

    // Reopen by clearing and clicking the first option in the dropdown popup ("Apple")
    b.click_at(ix, iy);
    send_key(b, KeyCode::CharA, true);
    send_key(b, KeyCode::CharX, true); // clears input value
    b.update();
    CHECK(b.open_datalist_node() == b.document()->get_element_by_id("fruit"));
    // First row in dropdown sits right below ibb.y + ibb.h + 2 + 13
    b.click_at(static_cast<int>(ibb.x + 20.0f), static_cast<int>(ibb.y + ibb.h + 14.0f));
    b.update();
    CHECK(b.open_datalist_node() == nullptr);
    CHECK(b.document()->get_element_by_id("fruit")->get_control_value() == "Apple");
}

// Selections of text fields by script: the answers of Chromium. A position inside a surrogate pair is left out, we have none
constexpr const char* kSelectionPage = R"JS(function selt(){ const R={}, h=document.createElement('div'); document.body.appendChild(h); const t=(n,f)=>{ let v; try { v=f(); } catch(e) { v='!'+e.name; } R[n]=v===undefined?'undefined':v; };
const S=(e)=>[e.selectionStart,e.selectionEnd,e.selectionDirection];
h.innerHTML='<input id=a value="h\u00e4llo \ud83d\ude00 w"><textarea id=b>one\ntwo</textarea><input id=c><input id=p type=password value=abc><input id=n type=number value=12><input id=m type=email value=a@b><input id=k type=checkbox><input id=u type=url value=x><input id=se type=search value=abc><input id=te type=tel value=1><input id=bt type=button value=x>';
const $=(x)=>h.querySelector('#'+x), a=$('a'), b=$('b'), c=$('c');
t('initial',()=>[S(a),S(b),S(c)]); t('focus',()=>{a.focus(); b.focus(); return [S(a),S(b)];});
t('range',()=>{a.setSelectionRange(1,3); return S(a);}); t('backward',()=>{a.setSelectionRange(1,3,'backward'); return S(a);}); t('bad dir',()=>{a.setSelectionRange(1,3,'x'); return S(a);});
t('beyond',()=>{a.setSelectionRange(4,99); return S(a);}); t('swapped',()=>{a.setSelectionRange(5,2); return S(a);}); t('negative',()=>{a.setSelectionRange(-1,-1); return S(a);}); t('null',()=>{a.setSelectionRange(null,null); return S(a);});
t('start set',()=>{a.setSelectionRange(2,4); a.selectionStart=6; const r=[S(a)]; a.selectionEnd=3; r.push(S(a)); a.selectionStart=1; r.push(S(a)); a.selectionEnd=5; r.push(S(a)); return r;});
t('dir set',()=>{a.selectionDirection='backward'; const r=[S(a)]; a.selectionStart=2; r.push(S(a)); a.selectionDirection='none'; r.push(S(a)); return r;});
t('value set',()=>{a.setSelectionRange(1,2); a.value='changed'; const r=[S(a)]; a.setSelectionRange(1,2); a.value='changed'; r.push(S(a)); a.value='c'; r.push(S(a)); return r;});
t('default value',()=>{c.defaultValue='abcdef'; const r=[S(c)]; c.setAttribute('value','xy'); r.push(S(c)); return r;});
t('select',()=>{b.select(); const r=[S(b)]; a.select(); r.push(S(a)); return r;});
t('ta set',()=>{b.setSelectionRange(2,5); b.value='one\ntwo\r\nthree'; return [S(b),b.value.length];});
t('ta text',()=>{const d=document.createElement('textarea'); d.textContent='abc'; const r=[S(d)]; d.setSelectionRange(1,2); d.textContent='abcd'; r.push(S(d)); return r;});
for (const i of ['p','n','m','k','u','se','te','bt']) t(i,()=>{ const r=[S($(i))]; try { $(i).setSelectionRange(0,1); r.push(S($(i))); } catch(e) { r.push(e.name); } try { $(i).selectionStart=0; r.push('ok'); } catch(e) { r.push(e.name); } try { $(i).select(); r.push('ok'); } catch(e) { r.push(e.name); } try { $(i).setRangeText('q'); r.push($(i).value); } catch(e) { r.push(e.name); } return r; });
t('rangetext',()=>{const r=[]; for (const m of ['select','start','end','preserve',undefined]) { a.value='0123456789'; a.setSelectionRange(3,6); a.setRangeText('ABC\u00e4',2,4,m); r.push(a.value,S(a)); } a.setSelectionRange(2,4); a.setRangeText('-'); r.push(a.value,S(a)); return r;});
t('rangetext bad',()=>{a.setRangeText('x',5,2);}); t('rangetext mode',()=>{a.setRangeText('x',1,2,'bad');});
t('type change',()=>{const d=document.createElement('input'); d.value='abc'; d.setSelectionRange(1,2); d.type='number'; const r=[S(d)]; d.type='text'; r.push(S(d),d.value); return r;});
t('reset',()=>{const f=document.createElement('form'), d=document.createElement('input'); d.defaultValue='ab'; f.append(d); d.value='long text'; d.setSelectionRange(1,5); f.reset(); return S(d);});
t('detached',()=>{const d=document.createElement('input'); d.value='abcdef'; d.setSelectionRange(1,4); return S(d);});
t('newlines',()=>{const d=document.createElement('textarea'); d.value='a\r\nb'; d.setSelectionRange(1,3); return [S(d), d.value.length];});
t('desc',()=>['selectionStart','selectionEnd','selectionDirection','setSelectionRange'].map((k)=>{const d=Object.getOwnPropertyDescriptor(HTMLInputElement.prototype,k); return d&&typeof d.set+d.enumerable;}));
t('getSelection',()=>{b.value='text'; b.focus(); b.setSelectionRange(1,3); return [String(getSelection()),document.activeElement.id,getSelection().type];});
h.remove(); return R; })JS";
constexpr std::string_view kSelections = R"TXT(initial [[0,0,"forward"],[0,0,"forward"],[0,0,"forward"]]
focus [[0,0,"forward"],[0,0,"forward"]]
range [1,3,"forward"]
backward [1,3,"backward"]
bad dir [1,3,"forward"]
beyond [4,10,"forward"]
swapped [2,2,"forward"]
negative [10,10,"forward"]
null [0,0,"forward"]
start set [[6,6,"forward"],[3,3,"forward"],[1,3,"forward"],[1,5,"forward"]]
dir set [[1,5,"backward"],[2,5,"backward"],[2,5,"forward"]]
value set [[7,7,"forward"],[1,2,"forward"],[1,1,"forward"]]
default value [[0,0,"forward"],[0,0,"forward"]]
select [[0,7,"forward"],[0,1,"forward"]]
ta set [[13,13,"forward"],13]
ta text [[0,0,"forward"],[0,0,"forward"]]
p [[0,0,"forward"],[0,1,"forward"],"ok","ok","q"]
n [[null,null,null],"InvalidStateError","InvalidStateError","ok","InvalidStateError"]
m [[null,null,null],"InvalidStateError","InvalidStateError","ok","InvalidStateError"]
k [[null,null,null],"InvalidStateError","InvalidStateError","ok","InvalidStateError"]
u [[0,0,"forward"],[0,1,"forward"],"ok","ok","q"]
se [[0,0,"forward"],[0,1,"forward"],"ok","ok","q"]
te [[0,0,"forward"],[0,1,"forward"],"ok","ok","q"]
bt [[null,null,null],"InvalidStateError","InvalidStateError","ok","InvalidStateError"]
rangetext ["01ABC\u00e4456789",[2,6,"forward"],"01ABC\u00e4456789",[2,2,"forward"],"01ABC\u00e4456789",[6,6,"forward"],"01ABC\u00e4456789",[2,8,"forward"],"01ABC\u00e4456789",[2,8,"forward"],"01-C\u00e4456789",[2,3,"forward"]]
rangetext bad "!IndexSizeError"
rangetext mode "!TypeError"
type change [[null,null,null],[0,0,"forward"],""]
reset [2,2,"forward"]
detached [1,4,"forward"]
newlines [[1,3,"forward"],3]
desc ["functiontrue","functiontrue","functiontrue","undefinedtrue"]
getSelection ["ex","b","Range"]
)TXT";

void test_field_selections_by_script() {
    Browser b(800, 600, true);
    if (!b.js_engine().available()) return;
    CHECK(b.load_html("<!doctype html><body><script>" + std::string(kSelectionPage) + "</script>", Url::parse("https://example.test/sel")));
    b.update();
    std::string res;
    CHECK(b.js_engine().eval("const R = selt(); Object.keys(R).map(k => k + ' ' + JSON.stringify(R[k]).replace(/[^ -~]/g, c => '\\\\u' + c.charCodeAt(0).toString(16).padStart(4, '0')) + '\\n').join('')", &res));
    std::string_view got = res, want = kSelections;
    while (!want.empty()) {
        const auto line = [](std::string_view& s) {
            const std::string_view l = s.substr(0, s.find('\n'));
            s.remove_prefix(std::min(s.size(), l.size() + 1));
            return l;
        };
        const std::string_view g = line(got), w = line(want);
        if (g != w) std::fprintf(stderr, "  got:  %.*s\n  want: %.*s\n", static_cast<int>(g.size()), g.data(), static_cast<int>(w.size()), w.data());
        CHECK(g == w);
    }
    CHECK(got.empty());
    for (int n = 0; n < 5; ++n) b.js_engine().tick_timers(4.0); // the events of all these
    CHECK(b.js_engine().eval("var ev = [], i = document.body.appendChild(document.createElement('input')); i.value = 'hello'; for (const k of ['select', 'selectionchange']) document.addEventListener(k, e => ev.push(k[6] || 's', e.target === i, e.bubbles)); i.setSelectionRange(1, 3); ev.push('now')", nullptr));
    for (int n = 0; n < 5; ++n) b.js_engine().tick_timers(4.0);
    CHECK(b.js_engine().eval("i.setSelectionRange(1, 3); ev.join()", &res) && res == "now,i,true,true,s,true,true");
}

// The same by keys and mouse
void test_field_selections_by_hand() {
    Browser b(800, 600, true);
    CHECK(b.load_html("<!doctype html><style>body { margin: 0 } input, textarea { display: block; margin: 0; border: 0; padding: 0; font: 16px monospace; width: 200px } textarea { height: 60px }</style>"
                      "<input id=i><textarea id=t></textarea><input id=p type=password><input id=c style='text-align: center'>", Url::parse("https://example.test/hand")));
    b.update();
    const auto node = [&](const char* id) { return b.document()->get_element_by_id(id); };
    const auto at = [&](const char* id) { const Node* n = node(id); return std::to_string(n->selection_anchor) + "-" + std::to_string(n->caret); };
    Node* i = node("i");
    const Rect box = b.layout_root()->find_box(i)->content_box;
    const int top = static_cast<int>(b.chrome_height()), y = top + static_cast<int>(box.y + box.h / 2);
    FontEngine fonts;
    const float ch = fonts.measure_text("0", FontFamily::Mono, 16.0f, 400, false);
    const auto x = [&](float chars) { return static_cast<int>(std::lround(chars * ch)); };
    uint64_t now = 1000;
    const auto press = [&](int px, int py, bool shift = false) { send_mouse(b, EventType::MouseDown, px, py, 0, 1, shift, now += 1000); };
    const auto drag = [&](int px, int py) { send_mouse(b, EventType::MouseMove, px, py, 0, 1, false, now += 10); };
    const auto release = [&](int px, int py) { send_mouse(b, EventType::MouseUp, px, py, 0, 0, false, now += 10); };

    const auto click_into = [&](const char* id) {
        const Rect r = b.layout_root()->find_box(node(id))->content_box;
        press(static_cast<int>(r.x + r.w / 2), top + static_cast<int>(r.y + r.h / 2));
        release(static_cast<int>(r.x + r.w / 2), top + static_cast<int>(r.y + r.h / 2));
    };

    press(x(0), y);
    release(x(0), y);
    send_text(b, "one two, th\xC3\xA4t");
    CHECK(at("i") == "14-14");
    send_key(b, KeyCode::Left, false, true);
    send_key(b, KeyCode::Left, false, true);
    CHECK(at("i") == "14-11");
    send_key(b, KeyCode::CharC, true);
    send_key(b, KeyCode::Left); // to the left end of the selection
    CHECK(at("i") == "11-11");
    send_key(b, KeyCode::Left, true);
    CHECK(at("i") == "9-9");
    send_key(b, KeyCode::Left, true, true);
    CHECK(at("i") == "9-4");
    send_text(b, "2");
    CHECK(i->get_control_value() == "one 2th\xC3\xA4t" && at("i") == "5-5");
    send_key(b, KeyCode::CharV, true);
    CHECK(i->get_control_value() == "one 2\xC3\xA4tth\xC3\xA4t");
    send_key(b, KeyCode::Backspace, true);
    CHECK(i->get_control_value() == "one th\xC3\xA4t");
    send_key(b, KeyCode::CharA, true);
    CHECK(at("i") == "0-9");
    send_key(b, KeyCode::Delete);
    CHECK(i->get_control_value().empty());

    send_text(b, "abc def ghi");
    b.update();
    press(x(1), y);
    drag(x(5), y);
    b.update();
    release(x(5), y);
    CHECK(at("i") == "1-5");
    const auto* marks = b.layout_root()->find_box(i)->marks.get();
    CHECK(marks && marks->selected.size() == 1 && std::fabs(marks->selected[0].x - ch) < 1.0f && std::fabs(marks->selected[0].w - 4 * ch) < 1.0f && marks->caret.w == 0.0f);
    press(x(9), y, true);
    release(x(9), y);
    CHECK(at("i") == "1-9");
    const auto clicks = [&](int count, int px, int py) {
        now += 1000;
        for (int n = 0; n < count; ++n) {
            send_mouse(b, EventType::MouseDown, px, py, 0, 1, false, now += 50);
            if (n + 1 < count) send_mouse(b, EventType::MouseUp, px, py, 0, 0, false, now += 10);
        }
    };
    clicks(2, x(5.3f), y);
    CHECK(at("i") == "4-7");
    drag(x(1), y);
    CHECK(at("i") == "7-0"); // by words, with the one that was clicked
    release(x(1), y);
    clicks(3, x(5.3f), y);
    release(x(5.3f), y);
    CHECK(at("i") == "0-11");

    // A long text scrolls with its caret
    send_text(b, std::string(60, 'x'));
    b.update();
    CHECK(i->scroll_left > 30 * ch);
    send_key(b, KeyCode::Home);
    CHECK(i->scroll_left == 0.0f);

    // Lines are wrapped between words; Up and Down keep the column
    Node* t = node("t");
    click_into("t");
    const size_t fits = static_cast<size_t>(200.0f / ch);
    const std::string first = std::string(fits - 4, 'a') + " ";
    send_text(b, first + "bbbbbb\ncc");
    b.update();
    CHECK(b.layout_root()->find_box(t)->inline_runs.size() == 3);
    send_key(b, KeyCode::Up);
    CHECK(t->caret == first.size() + 2);
    send_key(b, KeyCode::Up);
    CHECK(t->caret == 2);
    send_key(b, KeyCode::End);
    CHECK(t->caret == first.size() - 1);
    send_key(b, KeyCode::Down);
    CHECK(t->caret == first.size() + 6);
    send_key(b, KeyCode::Home, false, true);
    CHECK(t->selection_anchor == first.size() + 6 && t->caret == first.size());
    send_key(b, KeyCode::End, true);
    for (int n = 0; n < 6; ++n) send_key(b, KeyCode::Return);
    b.update();
    CHECK(t->scroll_top > 0.0f && std::fabs(b.layout_root()->find_box(t)->content_box.h - 60.0f) < 1.0f);

    // What a password is must not reach the clipboard
    click_into("p");
    PlatformWindow::set_clipboard_text("before");
    send_text(b, "secret word");
    send_key(b, KeyCode::Left, true, true);
    CHECK(at("p") == "11-0");
    send_key(b, KeyCode::CharC, true);
    CHECK(PlatformWindow::get_clipboard_text() == "before");

    // Centered text: its marks and its places for the mouse
    Node* c = node("c");
    click_into("c");
    send_text(b, "abcd");
    b.update();
    const Rect cb = b.layout_root()->find_box(c)->content_box;
    press(static_cast<int>(100.0f - ch), top + static_cast<int>(cb.y + cb.h / 2));
    release(static_cast<int>(100.0f - ch), top + static_cast<int>(cb.y + cb.h / 2));
    CHECK(at("c") == "1-1");

    // Tab selects what is in an <input>
    send_key(b, KeyCode::Tab, false, true);
    CHECK(b.focused_node() == node("p") && at("p") == "0-11");
}

void test_modern_inputs_color_date_time() {
    Browser b(800, 600, true);
    const std::string html = R"HTML(<!doctype html>
<html><head><style>
  body { margin: 0; padding: 20px; font-family: sans-serif; }
  input { display: block; width: 140px; margin-bottom: 16px; }
</style></head><body>
  <input id="col" type="color" value="#FF00AA">
  <input id="col-bad" type="color" value="not-a-color">
  <input id="dt" type="date" value="2024-02-28" min="2024-01-01" max="2026-12-31">
  <input id="tm" type="time" value="23:59">
  <script>
    window.__mLog = [];
    ['col', 'dt', 'tm'].forEach(function(id) {
      const el = document.getElementById(id);
      el.addEventListener('input', e => window.__mLog.push(e.target.id + ':in:' + e.target.value));
      el.addEventListener('change', e => window.__mLog.push(e.target.id + ':ch:' + e.target.value));
    });
  </script>
</body></html>)HTML";
    CHECK(b.load_html(html, Url::parse("https://example.test/modern")));
    b.update();

    Node* col = b.document()->get_element_by_id("col");
    Node* col_bad = b.document()->get_element_by_id("col-bad");
    Node* dt = b.document()->get_element_by_id("dt");
    Node* tm = b.document()->get_element_by_id("tm");
    CHECK(col && col_bad && dt && tm);

    // 1. Value normalization / sanitization
    CHECK(col->get_control_value() == "#ff00aa");
    CHECK(col_bad->get_control_value() == "#000000");
    CHECK(dt->get_control_value() == "2024-02-28");
    CHECK(tm->get_control_value() == "23:59");

    // Color swatch FillRect with RGB(255, 0, 170) is rendered into DisplayList
    bool found_swatch = false;
    for (const DrawCmd& cmd : b.display_list().cmds) {
        if (cmd.op == DrawOp::FillRect && cmd.color.r == 255 && cmd.color.g == 0 && cmd.color.b == 170) {
            found_swatch = true;
            break;
        }
    }
    CHECK(found_swatch);

    // 2. Interactive <input type="color">: popup swatch click + keyboard step + direct typing
    int cx = 0, cy = 0;
    Rect cbb{};
    CHECK(box_center(b, "col", cx, cy, &cbb));
    b.click_at(cx, cy);
    b.update();
    CHECK(b.open_picker_node() == col);
    // Click first swatch (#ef4444) in color picker popup (pr.x + 8 + 12, pr.y + 8 + 12)
    b.click_at(static_cast<int>(cbb.x + 20.0f), static_cast<int>(cbb.y + cbb.h + 22.0f));
    b.update();
    CHECK(b.open_picker_node() == nullptr);
    CHECK(col->get_control_value() == "#ef4444");

    // Direct typing a valid hex color normalizes to #rrggbb and fires input + change
    send_text(b, "#12AB34");
    b.update();
    CHECK(col->get_control_value() == "#12ab34");

    std::string res;
    CHECK(b.js_engine().eval("window.__mLog.join('|')", &res) &&
          res == "col:in:#ef4444|col:ch:#ef4444|col:in:#12ab34|col:ch:#12ab34");

    // 3. Interactive <input type="date">: leap-year day stepping, segment switching, direct typing, popup click
    CHECK(b.js_engine().eval("window.__mLog = []; 'ok'", &res));
    int dx = 0, dy = 0;
    Rect dbb{};
    CHECK(box_center(b, "dt", dx, dy, &dbb));
    b.click_at(dx, dy);
    b.update();
    CHECK(b.open_picker_node() == dt);
    // Close popup with Escape, then step day forward across leap day 2024-02-29 -> 2024-03-01
    send_key(b, KeyCode::Escape);
    send_key(b, KeyCode::Up);
    CHECK(dt->get_control_value() == "2024-02-29");
    send_key(b, KeyCode::Up);
    CHECK(dt->get_control_value() == "2024-03-01");
    // Left switches to month segment; Up advances month -> 2024-04-01
    send_key(b, KeyCode::Left);
    send_key(b, KeyCode::Up);
    CHECK(dt->get_control_value() == "2024-04-01");
    // Left switches to year segment; Up advances year -> 2025-04-01
    send_key(b, KeyCode::Left);
    send_key(b, KeyCode::Up);
    CHECK(dt->get_control_value() == "2025-04-01");
    // Direct typing YYYY-MM-DD
    send_text(b, "2026-07-04");
    CHECK(dt->get_control_value() == "2026-07-04");
    CHECK(b.js_engine().eval("window.__mLog.indexOf('dt:in:2024-02-29') >= 0 && window.__mLog.indexOf('dt:ch:2026-07-04') >= 0", &res) &&
          res == "true");

    // 4. Interactive <input type="time">: minute wrap 23:59 -> 00:00, hour stepping, direct typing, popup +H click
    CHECK(b.js_engine().eval("window.__mLog = []; 'ok'", &res));
    int tx = 0, ty = 0;
    Rect tbb{};
    CHECK(box_center(b, "tm", tx, ty, &tbb));
    b.click_at(tx, ty);
    b.update();
    CHECK(b.open_picker_node() == tm);
    send_key(b, KeyCode::Escape);
    send_key(b, KeyCode::Up); // default segment = minute -> wraps 23:59 to 00:00
    CHECK(tm->get_control_value() == "00:00");
    send_key(b, KeyCode::Left); // switch to hour segment
    send_key(b, KeyCode::Up);   // -> 01:00
    CHECK(tm->get_control_value() == "01:00");
    send_text(b, "14:35");
    CHECK(tm->get_control_value() == "14:35");
    // Reopen time picker via Space and click +H button (pr.x + 16 + 20, pr.y + 10 + 12)
    send_key(b, KeyCode::Space);
    b.update();
    CHECK(b.open_picker_node() == tm);
    b.click_at(static_cast<int>(tbb.x + 36.0f), static_cast<int>(tbb.y + tbb.h + 24.0f));
    b.update();
    CHECK(tm->get_control_value() == "15:35");
    CHECK(b.js_engine().eval("window.__mLog.indexOf('tm:in:00:00') >= 0 && window.__mLog.indexOf('tm:ch:15:35') >= 0", &res) &&
          res == "true");
}

} // namespace

void run_editing_forms_tests() {
    test_contenteditable_interactive_editing();
    test_multinode_text_selection_and_highlights();
    test_html_drag_and_drop();
    test_datalist_interactive_dropdown();
    test_field_selections_by_script();
    test_field_selections_by_hand();
    test_modern_inputs_color_date_time();
}
