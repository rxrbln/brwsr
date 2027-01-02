// alert(), confirm(), prompt(), print() and beforeunload, and their box in the window
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/async_host.h"
#include "browser/browser.h"
#include "browser/dialog.h"
#include "file_server.h"
#include "html/parser.h"
#include "test_dir.h"

#include <chrono>
#include <functional>
#include <string>
#include <thread>
#include <vector>

void record_test_result(bool ok, const char* file, int line, const char* expr);
void run_dialog_tests();

namespace {

using namespace brwsr;

#define CHECK(cond) record_test_result((cond), __FILE__, __LINE__, #cond)

// A browser whose user gives the answers in turn, the last one again and again
struct Asked {
    Browser b{400, 300, true};
    std::vector<DialogAnswer> answers;
    std::string log;
    size_t next = 0;
    explicit Asked(std::vector<DialogAnswer> a) : answers(std::move(a)) {
        b.set_dialog_handler([this](const Dialog& d) {
            log += std::string(log.empty() ? "" : "|") + "ACPLXH"[static_cast<int>(d.kind)] + (d.may_block ? "+" : "") + ":" + d.message + (d.text.empty() ? "" : "=" + d.text);
            return answers[std::min(next++, answers.size() - 1)];
        });
    }
    void load(const std::string& html, const char* url = "https://example.com/a") {
        b.load_html(html, Url::parse(url));
        turn();
    }
    void turn() { for (int i = 0; i < 4; ++i) b.tick_frame(true, 0.016f); }
    std::string eval(const std::string& code) {
        std::string out, err;
        b.js_engine().eval(code, &out, &err);
        return err.empty() ? out : err;
    }
    void click() {
        InputEvent ev{};
        ev.x = ev.y = 290;
        for (const EventType type : {EventType::MouseDown, EventType::MouseUp}) {
            ev.type = type;
            b.handle_event(ev);
        }
    }
    std::string title() { return b.document()->title(); }
};

bool same(const std::string& got, const std::string& want) {
    if (got != want) std::fprintf(stderr, "  got:  %s\n  want: %s\n", got.c_str(), want.c_str());
    return got == want;
}

// From Chromium
void test_interfaces() {
    Asked p({{true, false, "t"}});
    p.load("<body></body>");
    CHECK(same(p.eval("['alert','confirm','prompt','print'].map((k) => { const d = Object.getOwnPropertyDescriptor(window, k); return k + d.value.length + d.enumerable + d.configurable + d.writable; }).join()"),
               "alert0truetruetrue,confirm0truetruetrue,prompt0truetruetrue,print0truetruetrue"));
    CHECK(same(p.eval("const name = (f) => { try { f(); return 'none'; } catch (e) { return e.name; } };"
                      "[() => alert(Symbol()), () => confirm(Symbol()), () => prompt('', Symbol()), () => alert.call({}, 'x'), () => new alert('x'), () => new BeforeUnloadEvent('x')].map(name).join()"),
               "TypeError,TypeError,TypeError,TypeError,TypeError,TypeError"));
    CHECK(same(p.eval("const unload = (h) => { const e = document.createEvent('BeforeUnloadEvent'); e.initEvent('beforeunload', false, true); onbeforeunload = h; const r = dispatchEvent(e); onbeforeunload = null; return [r, e.defaultPrevented, e.returnValue].join(); };"
                      "[() => undefined, () => null, () => false, () => '', () => 'x', (e) => { e.returnValue = 'y'; }, (e) => { e.returnValue = 'y'; return 'z'; }, (e) => { e.preventDefault(); }, () => 5].map(unload).join('|')"),
               "true,false,|true,false,|false,true,false|false,true,|false,true,x|true,false,y|false,true,y|false,true,|false,true,5"));
    CHECK(same(p.eval("const f = document.createElement('iframe'); document.body.append(f); const w = f.contentWindow;"
                      "const got = [w.alert === alert, w.alert === w.alert, w.print === print, w.confirm.name, Object.keys(w).includes('alert')]; f.remove(); [...got, w.confirm('x'), w.prompt('x')].join()"),
               "false,true,false,confirm,true,false,"));
    CHECK(p.log.empty());
}

void test_answers() {
    Asked p({{}, {true, false, {}}, {false, false, "no"}, {true, false, "ja"}, {true, true, {}}, {true, false, "never"}});
    p.load("<body></body>");
    CHECK(same(p.eval("[alert('a\\r\\nb\\rc'), confirm(), prompt('q', 'd'), prompt(null, undefined), alert(undefined), confirm('blocked'), prompt('blocked')].join()"), ",true,,ja,,false,"));
    CHECK(same(p.log, "A:a\nb\nc|C+:|P+:q=d|P+:null|A+:undefined"));
    p.load("<body></body>"); // another page may ask again
    CHECK(same(p.eval("prompt()"), "never"));

    Browser nobody(400, 300, true);
    nobody.load_html("<body></body>", Url::parse("https://example.com/"));
    std::string out;
    nobody.js_engine().eval("[alert(1), confirm(1), String(prompt(1)), print()].join()", &out, nullptr);
    CHECK(same(out, ",false,null,"));
}

// The time of the user is not that of the script
void test_time() {
    JsEngine js;
    auto doc = parse_html("<body></body>");
    js.attach(doc.get(), "https://example.com/", 400, 300);
    js.set_task_limit(300);
    js.set_dialog_handlers({[](const JsEngine::DialogCall&) { std::this_thread::sleep_for(std::chrono::milliseconds(400)); return JsEngine::DialogResult{true, {}}; }, {}, {}});
    std::string out, err;
    js.eval("let n = 0; document.body.onclick = () => { confirm(); for (let i = 0; i < 1e5; ++i) ++n; }; document.body.click(); for (let i = 0; i < 1e5; ++i) ++n; n", &out, &err);
    CHECK(same(out + err, "200000"));
}

void test_frames() {
    Asked p({{true, false, {}}});
    const std::string ask = "srcdoc='<script>parent.postMessage([confirm(1), prompt(2) === null].join(), \"*\")</script>'";
    for (const auto& [frame, want] : {std::pair<std::string, std::string>{ask, "true,false"}, {"sandbox='allow-scripts allow-same-origin' " + ask, "false,true"},
                                      {"sandbox='allow-scripts allow-modals' " + ask, "false,true"}, {"sandbox='allow-scripts allow-same-origin allow-modals' " + ask, "true,false"}}) {
        p.log.clear();
        p.load("<body><script>onmessage = (e) => document.title = e.data</script><iframe " + frame + "></iframe></body>");
        CHECK(same(p.title(), want) && same(p.log, want[0] == 't' ? "C:1|P+:2" : ""));
    }
}

void test_print() {
    Asked p({{}});
    p.load("<body><iframe id=f srcdoc='<body></body>'></iframe><script>const log = []; const tell = (w, n) => { for (const t of ['beforeprint', 'afterprint']) w.addEventListener(t, () => log.push(n + t)); };"
           "tell(window, 'page '); addEventListener('load', () => { log.push('load'); tell(f.contentWindow, 'frame '); print(); }); print(); print(); log.push('script');</script></body>");
    CHECK(same(p.eval("log.join()"), "script,load,page beforeprint,frame beforeprint,page afterprint,frame afterprint") && p.log.starts_with("X:"));
    CHECK(same(p.eval("log.length = 0; f.contentWindow.print(); log.join()"), "frame beforeprint,frame afterprint"));
    p.log.clear();
    p.load("<body><iframe id=f sandbox='allow-scripts allow-same-origin' srcdoc='<body></body>'></iframe></body>");
    CHECK(same(p.eval("let n = 0; f.contentWindow.onbeforeprint = () => ++n; f.contentWindow.print(); n"), "0") && p.log.empty());
}

void test_leaving() {
    const std::string leave = "L:Changes that you made may not be saved.";
    const std::string page = "<title>here</title><body><script>var n = 0; onbeforeunload = (e) => { ++n; alert('not now'); return 'x'; }</script><iframe id=f srcdoc='<script>onbeforeunload = (e) => e.preventDefault()</script>'></iframe></body>";
    const FileServer server({{"/a", {"text/html", page}}, {"/b", {"text/html", "<title>there</title>"}}});
    const std::string a = server.origin + "/a", b = server.origin + "/b";
    {
        Asked p({{}, {true, false, {}}});
        p.b.navigate(a);
        p.turn();
        CHECK(p.b.navigate(b) && same(p.title(), "there") && p.log.empty()); // the user did nothing there
        p.b.navigate(a);
        p.turn();
        p.click();
        CHECK(!p.b.navigate(b) && same(p.title(), "here") && same(p.log, leave) && same(p.eval("n"), "1"));
        CHECK(p.b.navigate(b) && same(p.title(), "there") && same(p.log, leave + "|" + leave));
    }
    for (const char* how : {"location = 'b'", "location.reload()", "history.back()"}) {
        Asked p({{}, {true, false, {}}});
        p.b.navigate(b);
        p.b.navigate(a);
        p.turn();
        p.click();
        p.eval("window.kept = 1");
        for (int i = 1; i <= 2; ++i) {
            p.eval(how);
            p.turn();
            CHECK(same(p.eval("typeof kept"), i == 1 ? "number" : "undefined"));
        }
        CHECK(same(p.log, leave + "|" + leave) && same(p.title(), std::string(how) == "location.reload()" ? "here" : "there"));
    }
    { // the document of a frame
        Asked p({{}, {true, false, {}}});
        p.load("<body><iframe id=f srcdoc='<title>one</title><script>onbeforeunload = () => 1</script>'></iframe><script>var n = 0; onbeforeunload = () => ++n</script></body>");
        p.click();
        p.b.js_engine().note_user_activation(*p.b.document()->get_element_by_id("f")->iframe_doc);
        for (const auto& [next, want] : {std::pair<std::string, std::string>{"two", "one"}, {"three", "three"}}) {
            p.eval("f.srcdoc = '<title>" + next + "</title>'");
            p.turn();
            CHECK(same(p.eval("f.contentDocument.title"), want));
        }
        CHECK(same(p.log, leave + "|" + leave) && same(p.eval("n"), "0"));
    }
    { // a tab that is closed
        Asked p({{}, {true, false, {}}});
        p.b.navigate(a);
        p.b.new_tab(b, false);
        for (const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(20); p.b.tab_label(1) != "there" && std::chrono::steady_clock::now() < end; std::this_thread::sleep_for(std::chrono::milliseconds(1))) p.turn();
        p.click();
        p.b.close_tab(0);
        CHECK(p.b.tab_count() == 2);
        p.b.close_tab(0);
        CHECK(p.b.tab_count() == 1 && same(p.title(), "there"));
    }
}

// HTML 8.10.1.4: the user says who opens the addresses of a scheme
void test_protocol_handlers() {
    const std::string page = "<meta charset=utf-8><title>mail</title><body style='margin:0'><a id=a href='mailto:a b@c.d?x=\xC3\xA4&y=%20#z' style='display:block;height:300px'>x</a></body>";
    const FileServer server({{"/a", {"text/html", page}}, {"/mail", {"text/html", "<title>got</title>"}}});
    const TestDir dir("handlers");
    const std::string add = "navigator.registerProtocolHandler('MAILTO', 'mail?to=%s&again=%s')";
    const auto opens = [&](Asked& p, const std::string& how) {
        p.b.navigate(server.origin + "/a");
        p.turn();
        if (how == "click") p.click();
        else if (how == "address") p.b.navigate("mailto:x");
        else if (how == "typed") p.b.open_typed("mailto:x");
        else p.eval(how);
        p.turn();
        return p.title() == "got" ? p.b.current_url().str() : std::string("-");
    };
    const std::string got = server.origin + "/mail?to=mailto%3Aa%20b%40c.d%3Fx%3D%25C3%25A4%26y%3D%2520%23z&again=%s";
    {
        Asked p({{}, {true, false, {}}});
        p.b.set_config_dir(dir.path);
        p.b.navigate(server.origin + "/a");
        CHECK(same(p.eval(add + "; " + add + "; document.title"), "mail") && p.log.empty()); // the script goes on
        p.turn();
        CHECK(p.log.starts_with("H:127.0.0.1 will") && p.log.find('|') == p.log.npos && same(opens(p, "click"), "-"));
        p.eval(add);
        p.eval("navigator.registerProtocolHandler('web+x', 'mail?x=%s'); navigator.unregisterProtocolHandler('web+x', 'mail?x=%s')"); // before the question
        p.turn();
        CHECK(p.log.find('|') == p.log.npos); // not asked again
        p.eval("navigator.registerProtocolHandler('mailto', 'mail?to=%s&again=%s&2')");
        p.turn();
        CHECK(same(opens(p, "click"), got + "&2"));
    }
    Asked p({{true, false, {}}});
    p.b.set_config_dir(dir.path); // the next start
    CHECK(same(opens(p, "click"), got + "&2") && same(opens(p, "location = 'mailto:x'"), server.origin + "/mail?to=mailto%3Ax&again=%s&2") &&
          same(opens(p, "address"), server.origin + "/mail?to=mailto%3Ax&again=%s&2") &&
          same(opens(p, "typed"), server.origin + "/mail?to=mailto%3Ax&again=%s&2") && p.log.empty());
    CHECK(same(opens(p, "navigator.unregisterProtocolHandler('mailto', 'mail?to=%s&again=%s&2')"), "-") && same(opens(p, "click"), "-"));

    ProtocolHandlers h;
    h.add({"irc", "https://e.com/%s", true});
    CHECK(same(h.page_for(" IRC://me:pw@host/a b\n?c#d "), "https://e.com/irc%3A%2F%2Fhost%2Fa%2520b%3Fc%23d") && h.page_for("ircs://host/").empty() && h.page_for("").empty());
}

InputEvent key(KeyCode code, bool shift = false) {
    InputEvent ev{};
    ev.type = EventType::KeyDown;
    ev.key = code;
    ev.shift = shift;
    return ev;
}

// Keyboard, mouse and touch in the box; a long text stays in it
void test_box() {
    FontEngine fonts;
    const Rect area{0, 40, 300, 260};
    const auto shown = [&](DialogBox& box) {
        std::vector<DrawCmd> cmds;
        box.paint(cmds, fonts, area);
        return cmds;
    };
    const auto text_rect = [&](DialogBox& box, std::string_view text) {
        for (const DrawCmd& c : shown(box)) if (c.op == DrawOp::Text && c.text == text) return c.rect;
        return Rect{};
    };
    {
        DialogBox box({Dialog::Kind::Prompt, "example.com says", "Name?", "abc", true});
        shown(box);
        InputEvent text{};
        text.type = EventType::TextInput;
        text.text = "\xC3\xBC";
        CHECK(!box.handle(fonts, key(KeyCode::End)) && !box.handle(fonts, text) && !box.handle(fonts, key(KeyCode::Tab, true)) && !box.handle(fonts, key(KeyCode::Space))); // the mark
        CHECK(!box.handle(fonts, key(KeyCode::Tab)) && !box.handle(fonts, text) && box.handle(fonts, key(KeyCode::Return)));
        const DialogAnswer a = box.answer();
        CHECK(a.accepted && a.block && same(a.text, "abc\xC3\xBC\xC3\xBC"));
    }
    for (const auto& [code, accepted] : {std::pair{KeyCode::Return, true}, {KeyCode::Escape, false}}) {
        DialogBox box({Dialog::Kind::Confirm, "t", "m", {}, false});
        CHECK(box.handle(fonts, key(code)) && box.answer().accepted == accepted);
    }
    for (const bool touch : {false, true}) for (const char* label : {"OK", "Cancel"}) {
        DialogBox box({Dialog::Kind::Confirm, "t", "m", {}, false});
        const Rect r = text_rect(box, label);
        InputEvent ev{};
        ev.fx = r.x + 4, ev.fy = r.y + 4;
        ev.x = static_cast<int>(ev.fx), ev.y = static_cast<int>(ev.fy);
        ev.type = touch ? EventType::TouchUp : EventType::MouseUp;
        CHECK(r.w > 0 && !box.handle(fonts, ev)); // pressed elsewhere
        ev.type = touch ? EventType::TouchDown : EventType::MouseDown;
        CHECK(!box.handle(fonts, ev));
        ev.type = touch ? EventType::TouchUp : EventType::MouseUp;
        CHECK(box.handle(fonts, ev) && box.answer().accepted == (label[0] == 'O'));
    }
    std::string words, letters(200000, 'x');
    for (int i = 0; i < 20000; ++i) words += "word ";
    for (const std::string& message : {words, letters, std::string(5000, '\n')}) {
        DialogBox box({Dialog::Kind::Alert, "t", message, {}, false});
        size_t lines = 0;
        bool inside = true;
        for (const DrawCmd& c : shown(box)) if (c.op == DrawOp::Text) {
            ++lines;
            inside &= c.rect.y >= area.y && c.rect.y + 20 <= area.y + area.h && c.rect.x + fonts.measure_text(c.text, FontFamily::Sans, 14, 400, false) <= 300;
        }
        CHECK(inside && lines > 5 && lines < 14);
    }
    CHECK(wrapped_lines(fonts, "a b\n\nc", 200, {FontFamily::Sans, 14}, 9) == (std::vector<std::string>{"a b", "", "c"}));
}

#ifndef BRWSR_KRNL
// The script waits, the window does not
void test_window() {
    struct Host {
        AsyncBrowserHost h{400, 300};
        ~Host() { h.shutdown(); }
        std::string title() {
            const auto s = h.latest_snapshot();
            return s ? s->title.substr(0, s->title.find(" \xE2\x80\x94")) : std::string();
        }
        bool wait(const std::function<bool()>& done) {
            for (const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(20); !done(); std::this_thread::sleep_for(std::chrono::milliseconds(2))) {
                if (std::chrono::steady_clock::now() >= end) return false;
                h.tick_compositor(false, 0.01f);
            }
            return true;
        }
        void click() {
            InputEvent ev{};
            ev.x = 200, ev.y = 280;
            for (const EventType type : {EventType::MouseDown, EventType::MouseUp}) {
                ev.type = type;
                h.handle_event(ev);
            }
        }
    };
    {
        Host p;
        p.h.navigate("data:text/html,<title>start</title><script>setTimeout(() => { document.title = confirm('1') + prompt('2', 'x') + confirm('3') }, 50)</script>");
        for (const KeyCode code : {KeyCode::Return, KeyCode::Return, KeyCode::Escape}) {
            CHECK(p.wait([&] { return p.h.asks(); }) && p.title() != "truexfalse");
            p.h.handle_event(key(code));
        }
        CHECK(p.wait([&] { return p.title() == "truexfalse"; }));
    }
    { // the user goes on with another page
        Host p;
        p.h.navigate("data:text/html,<title>start</title><script>setTimeout(() => { for (;;) alert(1) }, 50)</script>");
        CHECK(p.wait([&] { return p.h.asks(); }));
        p.h.navigate("data:text/html,<title>next</title>");
        CHECK(p.wait([&] { return p.title() == "next" && !p.h.asks(); }));
    }
    { // closing the window
        Host p;
        p.h.navigate("data:text/html,<title>start</title><body style='height:300px'><script>onbeforeunload = () => 1; onclick = () => document.title = 'clicked'</script>");
        CHECK(p.wait([&] { return p.title() == "start" && !p.h.latest_snapshot()->loading; }));
        p.click();
        CHECK(p.wait([&] { return p.title() == "clicked"; }));
        p.h.tick_compositor(false, 0.01f);
        InputEvent quit{};
        quit.type = EventType::Quit;
        for (const KeyCode code : {KeyCode::Escape, KeyCode::Return}) {
            CHECK(p.h.handle_event(quit) && p.wait([&] { return p.h.asks(); }) && !p.h.closed());
            p.h.handle_event(key(code));
            CHECK(p.wait([&] { return code == KeyCode::Return ? p.h.closed() : !p.h.closing(); }));
        }
    }
    Host p;
    p.h.navigate("data:text/html,<title>start</title>");
    CHECK(p.wait([&] { return p.title() == "start"; }));
    InputEvent quit{};
    quit.type = EventType::Quit;
    CHECK(p.h.handle_event(quit) && p.wait([&] { return p.h.closed(); }) && !p.h.handle_event(quit));
}
#endif

} // namespace

void run_dialog_tests() {
    test_interfaces();
    test_answers();
    test_time();
    test_frames();
    test_print();
    test_leaving();
    test_protocol_handlers();
    test_box();
#ifndef BRWSR_KRNL
    test_window();
#endif
}
