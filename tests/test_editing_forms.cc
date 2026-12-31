// Deterministic unit tests for contenteditable editing, multi-node selection,
// HTML Drag-and-Drop, <datalist>, and <input type="color|date|time">.
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"
#include "platform/platform.h"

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
    kd.ctrl = ctrl;
    kd.shift = shift;
    kd.alt = alt;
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
    const int x_end = static_cast<int>(std::round(pbb.x + 150.0f));  // inside/past "Gamma"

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
    send_key(b, KeyCode::CharX, true); // clears input value
    b.update();
    CHECK(b.open_datalist_node() == b.document()->get_element_by_id("fruit"));
    // First row in dropdown sits right below ibb.y + ibb.h + 2 + 13
    b.click_at(static_cast<int>(ibb.x + 20.0f), static_cast<int>(ibb.y + ibb.h + 14.0f));
    b.update();
    CHECK(b.open_datalist_node() == nullptr);
    CHECK(b.document()->get_element_by_id("fruit")->get_control_value() == "Apple");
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
    test_modern_inputs_color_date_time();
}
