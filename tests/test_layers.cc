// Fixed and sticky boxes: what covers what, and what moves when the page scrolls
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"

#include <cstdio>
#include <cstdlib>
#include <string>

void record_test_result(bool ok, const char* file, int line, const char* expr);
void run_layer_tests();

using namespace brwsr;

namespace {

#define CHECK(cond) record_test_result((cond), __FILE__, __LINE__, #cond)

struct Scrolled {
    Browser b{300, 200, true};
    explicit Scrolled(const std::string& html) {
        b.load_html("<!doctype html><style>body { margin: 0; height: 1000px } div { box-sizing: border-box }</style>" + html, Url::parse("https://layers.test/"));
    }
    bool is(int x, int y, int want) {
        b.update();
        b.render_software();
        SoftwareRenderer direct;
        direct.resize(300, 200);
        FontEngine fonts;
        direct.render(b.display_list(), fonts, b.scroll_y());
        const size_t at = (static_cast<size_t>(y) * 300u + static_cast<size_t>(x)) * 4u;
        bool same = true;
        for (const uint8_t* c : std::initializer_list<const uint8_t*>{b.software_renderer().pixels() + at, direct.pixels() + at}) {
            for (int i = 0; i < 3; ++i) same = same && std::abs(c[i] - ((want >> (16 - 8 * i)) & 255)) <= 2;
            if (!same) { std::fprintf(stderr, "  at %d,%d scrolled %g got: %02x%02x%02x, want: %06x\n", x, y, static_cast<double>(b.scroll_y()), c[0], c[1], c[2], static_cast<unsigned>(want)); return false; }
        }
        return true;
    }
    bool at(const char* point, const std::string& want) {
        std::string res, err;
        if (!b.js_engine().eval("(document.elementFromPoint(" + std::string(point) + ") || {}).id", &res, &err)) res = "error: " + err;
        if (res != want) std::fprintf(stderr, "  at %s got: %s, want: %s\n", point, res.c_str(), want.c_str());
        return res == want;
    }
    void scroll(float y) { b.set_scroll_y(y); }
};

// The containing block of a fixed box is the view, whatever stacking context it is in
void test_fixed_in_contexts() {
    Scrolled p("<div style='position: relative; z-index: 0; height: 1000px'><div style='opacity: .999; overflow: hidden; height: 50px'><div id=f style='position: fixed; top: 100px; left: 0; width: 100px; height: 20px; background: #f00'></div></div></div>"
               "<div style='position: absolute; top: 0; left: 200px; transform: translateY(40px)'><div id=t style='position: fixed; top: 100px; left: 0; width: 50px; height: 20px; background: #00f'></div></div>");
    for (const float y : {0.0f, 300.0f}) {
        p.scroll(y);
        CHECK(p.is(50, 110, 0xFF0000) && p.at("50, 110", "f") && p.is(50, 90, 0xFFFFFF));
    }
    p.scroll(50);
    CHECK(p.is(220, 100, 0x0000FF) && p.is(220, 120, 0xFFFFFF) && p.at("220, 100", "t"));
    std::string top, err;
    p.b.js_engine().eval("t.getBoundingClientRect().top + ' ' + f.getBoundingClientRect().top", &top, &err);
    CHECK(top == "90 100");
}

// z-index counts between boxes that move differently, too
void test_order_of_layers() {
    Scrolled p("<div style='position: relative; z-index: 0; height: 1000px'><div id=s style='position: sticky; top: 0; z-index: 10; height: 40px; background: #0f0'></div></div>"
               "<div style='position: relative; z-index: 0'><div id=f style='position: fixed; top: 0; left: 0; width: 100px; height: 60px; z-index: 9; background: #f00'></div></div>"
               "<div id=p style='position: absolute; z-index: 1; top: 0; left: 50px; width: 100px; height: 500px; background: #00f'></div>"
               "<div id=g style='position: fixed; z-index: 2; top: 20px; left: 80px; width: 10px; height: 10px; background: #ff0'></div>");
    for (const float y : {0.0f, 300.0f}) {
        p.scroll(y);
        CHECK(p.is(20, 10, 0xFF0000) && p.is(70, 10, 0x0000FF) && p.is(85, 25, 0xFFFF00) && p.is(200, 10, 0x00FF00) && p.is(70, 100, 0x0000FF));
        CHECK(p.at("20, 10", "f") && p.at("70, 10", "p") && p.at("85, 25", "g") && p.at("200, 10", "s"));
    }
    p.scroll(480); // the blue one is almost out of the view
    CHECK(p.is(70, 10, 0x0000FF) && p.is(70, 30, 0xFF0000) && p.is(120, 30, 0x00FF00) && p.is(120, 70, 0xFFFFFF));
}

void test_what_scrolls_over_fixed() {
    Scrolled p("<div style='position: fixed; z-index: -1; inset: 0; background: #ff0'></div><div style='margin: 150px 0 0 100px; width: 100px; height: 100px; background: #00f'></div>");
    CHECK(p.is(150, 160, 0x0000FF) && p.is(150, 20, 0xFFFF00) && p.is(20, 160, 0xFFFF00));
    p.scroll(150);
    CHECK(p.is(150, 20, 0x0000FF) && p.is(150, 120, 0xFFFF00) && p.is(20, 20, 0xFFFF00));
}

// Only what covers one of them leaves the picture of the page
void test_few_layers() {
    Scrolled none("<div style='position: relative; height: 50px; background: #00f'>text</div>");
    none.b.update();
    CHECK(none.b.display_list().layers.empty());
    Scrolled p("<div style='position: fixed; top: 0; left: 0; width: 100px; height: 20px; background: #f00'></div>"
               "<div style='position: absolute; top: 0; left: 150px; width: 50px; height: 900px; background: #00f'></div>"  // beside it
               "<div style='position: absolute; top: 0; left: 0; width: 50px; height: 0'></div>"                            // paints nothing
               "<div style='position: sticky; top: 30px; margin-left: 210px; height: 20px; background: #0f0'></div>"
               "<div style='position: absolute; top: 400px; left: 150px; width: 50px; height: 50px; background: #0ff'></div>");
    p.b.update();
    const DisplayList& dl = p.b.display_list();
    CHECK(dl.layers.size() == 2 && dl.layers[0].fixed && dl.layers[1].y.sticks());
    p.scroll(300);
    CHECK(p.is(50, 10, 0xFF0000) && p.is(170, 110, 0x00FFFF) && p.is(170, 90, 0x0000FF) && p.is(250, 40, 0x00FF00));
}

// An effect applies to all pieces of its group, a mask to those that move with it
void test_effects_around_layers() {
    Scrolled p("<div style='position: fixed; top: 0; left: 0; width: 60px; height: 60px; background: #fff'></div>"
               "<div style='position: relative; opacity: .5; height: 500px'>"
               "<div style='position: absolute; left: 0; top: 0; width: 100px; height: 300px; background: #000'></div><div style='position: absolute; left: 20px; top: 0; width: 100px; height: 300px; background: #000'></div>"
               "<div style='position: fixed; left: 200px; top: 0; width: 50px; height: 50px; background: #f00'></div><div style='position: absolute; left: 210px; top: 0; width: 20px; height: 300px; background: #00f'></div></div>");
    for (const float y : {0.0f, 100.0f}) {
        p.scroll(y);
        CHECK(p.is(10, 10, 0x808080) && p.is(50, 10, 0x808080) && p.is(50, 100, 0x808080) && p.is(110, 100, 0x808080)); // not twice where two overlap
        CHECK(p.is(205, 10, 0xFF8080) && p.is(220, 100, 0x8080FF));
    }
    Scrolled m("<div style='position: fixed; top: 0; left: 0; width: 60px; height: 20px; background: #0f0'></div>"
               "<div style='position: relative; z-index: 1; height: 400px; mask: linear-gradient(#000 0 0) 0 0 / 40px 100% no-repeat'>"
               "<div style='height: 400px; background: #00f'></div><div style='position: fixed; z-index: 1; top: 100px; left: 0; width: 10px; height: 10px; background: #f00'></div>"
               "<div style='position: absolute; z-index: 2; top: 0; left: 0; width: 50px; height: 400px; background: #ff0'></div></div>");
    m.scroll(50);
    CHECK(m.is(20, 10, 0xFFFF00) && m.is(5, 105, 0xFFFF00) && m.is(45, 10, 0x00FF00) && m.is(45, 105, 0xFFFFFF) && m.is(100, 105, 0xFFFFFF));
}

// A sticky box keeps the transform and the clip of what is around
void test_sticky_in_contexts() {
    Scrolled p("<div style='transform: translateX(100px); width: 100px; height: 600px'><div style='position: sticky; top: 10px; height: 20px; background: #f00'></div></div>"
               "<div style='position: absolute; top: 0; left: 250px; width: 20px; height: 600px; overflow: clip'><div style='position: sticky; top: 10px; width: 50px; height: 20px; background: #00f'></div></div>");
    p.scroll(200);
    CHECK(p.is(150, 20, 0xFF0000) && p.is(50, 20, 0xFFFFFF) && p.is(260, 20, 0x0000FF) && p.is(280, 20, 0xFFFFFF));
}

// A box whose filters change leaves the picture of the page while the GPU draws, with what covers it
void test_changing_filters() {
    const auto page = [](const char* around) {
        return std::string("<div style='") + around + "'><div id=f style='position: relative; width: 120px; height: 80px; background: #00f; filter: brightness(1)'><p style='margin: 0; width: 30px; height: 30px; background: #fff'></p></div>"
               "<div style='position: absolute; left: 60px; top: 0; width: 20px; height: 300px; background: #f00'></div></div>"
               "<div style='position: absolute; left: 200px; top: 0; width: 50px; height: 300px; background: #0f0'></div>";
    };
    Scrolled p(page("overflow: hidden; border-radius: 20px"));
    const auto set = [](Browser& b, const std::string& filter) {
        b.js_engine().eval("f.style.filter = '" + filter + "'");
        b.update();
        return b.display_list().layers.size();
    };
    if (!p.b.js_engine().available()) return;
    p.b.update();
    CHECK(p.b.display_list().layers.empty());
    CHECK(set(p.b, "brightness(.9)") == 0); // without a GPU it would be drawn anew for each frame either way
    p.b.set_on_gpu(true);
    set(p.b, "brightness(.8)");
    CHECK(set(p.b, "brightness(.5)") == 2); // the box, and the red one above it
    const size_t below = p.b.display_list().cmds.size();
    CHECK(p.is(100, 40, 0x000080) && p.is(20, 20, 0x808080) && p.is(70, 20, 0xFF0000) && p.is(220, 20, 0x00FF00) && p.is(1, 1, 0xFFFFFF)); // rounded off
    p.scroll(40);
    CHECK(p.is(100, 20, 0x000080) && p.is(70, 20, 0xFF0000) && p.is(100, 60, 0xFFFFFF));
    p.scroll(0);
    CHECK(set(p.b, "invert(1)") == 2 && p.b.display_list().cmds.size() == below && p.is(100, 40, 0xFFFF00) && p.is(70, 20, 0xFF0000));
    CHECK(p.b.has_active_work());
    for (int i = 0; i < 12; ++i) p.b.tick_frame(false, 0.05f);
    p.b.update();
    CHECK(p.b.display_list().layers.empty() && p.is(100, 40, 0xFFFF00)); // it rests
    Scrolled g(page("opacity: .5")); // a group stays whole
    g.b.set_on_gpu(true);
    for (const char* f : {"brightness(.8)", "brightness(.6)", "brightness(.5)"}) CHECK(set(g.b, f) == 0);
    CHECK(g.is(100, 40, 0x8080C0));
}

// The same for what moves, turns or fades; not after a single change, and with limits
void test_changing_boxes() {
    Scrolled p("<div id=a style='position: relative; width: 100px; height: 80px; background: #00f'></div>"
               "<div style='position: absolute; left: 150px; top: 0; width: 20px; height: 300px; background: #f00'></div>"
               "<div style='position: absolute; left: 200px; top: 100px; width: 50px; height: 50px; background: #0f0'></div>");
    if (!p.b.js_engine().available()) return;
    const auto run = [](Browser& b, const std::string& js) {
        b.js_engine().eval(js);
        b.update();
        return b.display_list().layers.size();
    };
    const auto rest = [](Browser& b) {
        for (int i = 0; i < 12; ++i) b.tick_frame(false, 0.05f);
        b.update();
        return b.display_list().layers.size();
    };
    p.b.set_on_gpu(true);
    p.b.update();
    CHECK(run(p.b, "a.style.transform = 'translateX(1px)'") == 0);
    CHECK(rest(p.b) == 0 && run(p.b, "a.style.transform = 'translateX(50px)'") == 0); // once in a while
    CHECK(run(p.b, "a.style.transform = 'translateX(100px)'") == 2);                 // it reaches the red one
    const DisplayList& dl = p.b.display_list();
    CHECK(dl.layers[0].own == OwnKind::Moves && dl.layers[1].own == OwnKind::None);
    CHECK(p.is(110, 20, 0x0000FF) && p.is(155, 20, 0xFF0000) && p.is(180, 20, 0x0000FF) && p.is(20, 20, 0xFFFFFF) && p.is(220, 120, 0x00FF00));
    CHECK(rest(p.b) == 0 && p.is(180, 20, 0x0000FF) && !p.b.has_active_work());
    run(p.b, "a.style.transform = 'rotate(10deg)'");
    CHECK(run(p.b, "a.style.transform = 'rotate(90deg)'") == 1 && p.b.display_list().layers[0].own == OwnKind::Scales);
    CHECK(p.is(15, 20, 0x0000FF) && p.is(5, 20, 0xFFFFFF));
    CHECK(rest(p.b) == 0);
    run(p.b, "a.style.transform = ''; a.style.opacity = .9");
    CHECK(run(p.b, "a.style.opacity = .5") == 1 && p.is(50, 50, 0x8080FF));
    // What its picture would take is limited, moving alone needs none
    Scrolled large("<style>div { position: absolute; width: 300px; height: 200px }</style><body><script>for (let i = 0; i < 2000; ++i) document.body.append(document.createElement('div'));"
                   "function all(f) { for (const e of document.querySelectorAll('div')) { e.style.background = '#00f'; e.style.border = '1px solid red'; f(e.style); } }</script>");
    large.b.set_on_gpu(true);
    large.b.update();
    for (const char* v : {".01", ".02"}) run(large.b, std::string("all(s => s.opacity = ") + v + ")");
    size_t own = 0, page = 0;
    for (const MovingLayer& l : large.b.display_list().layers)
        for (const DrawCmd& c : l.cmds) (l.own != OwnKind::None ? own : page) += c.op == DrawOp::PushLayer;
    CHECK(own == GlRenderer::kMaxLayerBytes * 3 / 16 / (300 * 200) && own + page == 2000);
    for (const char* v : {"1", "2"}) run(large.b, std::string("all(s => { s.opacity = 1; s.transform = 'translateX(") + v + "px)'; })");
    CHECK(large.b.display_list().layers.size() == 1 && large.b.display_list().cmds.empty());
    // Many that lie between other boxes: the order stays when there are no more layers for them
    std::string html = "<style>div, p { position: absolute; margin: 0; left: 0; top: 0; width: 200px; height: 100px }</style>";
    for (int i = 0; i < 60; ++i)
        html += "<div class=m style='left: " + std::to_string(i) + "px; background: rgb(0, 0, " + std::to_string(i) + ")'></div><p style='left: " + std::to_string(i) + "px; top: 50px; background: rgb(0, " + std::to_string(i) + ", 0)'></p>";
    Scrolled many(html);
    many.b.set_on_gpu(true);
    many.b.update();
    for (const char* v : {"1", "0"}) run(many.b, std::string("for (const e of document.querySelectorAll('.m')) e.style.transform = 'translateX(") + v + "px)'");
    const size_t n = many.b.display_list().layers.size();
    CHECK(n > 20 && n <= 34);
    for (const int x : {5, 20, 40, 100}) CHECK(many.is(x, 20, std::min(x, 59)) && many.is(x, 70, std::min(x, 59) << 8));
}

void test_changing_places() {
    Scrolled p("<style>#t::before { content: ''; position: absolute; left: 0; top: 180px; width: 20px; height: 20px; background: #0ff }</style>"
               "<div style='overflow: hidden; width: 100px; height: 50px'><div id=s style='width: 300px; height: 50px; background: linear-gradient(90deg, #00f 50%, #0f0 50%)'></div></div>"
               "<div id=a style='position: absolute; left: 0; top: 60px; width: 100px; height: 40px; background: #00f'><div id=i style='width: 10px; height: 10px; background: #f00'></div></div>"
               "<div id=w style='width: 50px; height: 30px; margin-top: 60px; background: #f0f'></div>"
               "<div id=f style='float: left; width: 30px; height: 30px; background: #ff0'></div><div id=t></div>");
    if (!p.b.js_engine().available()) return;
    const auto run = [&](const std::string& js) {
        p.b.js_engine().eval(js);
        p.b.update();
        size_t own = 0;
        for (const MovingLayer& l : p.b.display_list().layers) own += l.own == OwnKind::Moves;
        return own;
    };
    const auto rest = [&] {
        for (int i = 0; i < 12; ++i) p.b.tick_frame(false, 0.05f);
        return run("");
    };
    p.b.update();
    run("a.style.left = '1px'");
    CHECK(run("a.style.left = '2px'") == 0); // not without OpenGL
    p.b.set_on_gpu(true);
    CHECK(rest() == 0 && run("a.style.left = '10px'") == 0 && rest() == 0);
    run("a.style.left = '20px'");
    CHECK(run("a.style.left = '50px'") == 1 && p.is(55, 65, 0xFF0000) && p.is(145, 95, 0x0000FF) && p.is(45, 65, 0xFFFFFF));
    CHECK(run("i.style.color = '#123'") == 1 && rest() == 0 && p.is(145, 95, 0x0000FF) && !p.b.has_active_work());
    // In the flow, cut by the box around it
    run("s.style.marginLeft = '-50px'");
    CHECK(run("s.style.marginLeft = '-100px'") == 1 && p.is(40, 20, 0x0000FF) && p.is(60, 20, 0x00FF00) && p.is(110, 20, 0xFFFFFF));
    CHECK(rest() == 0 && p.is(60, 20, 0x00FF00));
    run("w.style.width = '60px'; f.style.marginLeft = '5px'");
    CHECK(run("w.style.width = '90px'; f.style.marginLeft = '9px'") > 0 && p.is(85, 125, 0xFF00FF) && p.is(95, 125, 0xFFFFFF) && p.is(5, 150, 0xFFFFFF) && p.is(36, 150, 0xFFFF00));
    CHECK(rest() == 0);
    // Generated boxes, and what a transition changes
    run("document.head.append(Object.assign(document.createElement('style'), { textContent: '#t::before { left: var(--x, 0) }' })); t.style.setProperty('--x', '10px')");
    run("t.style.setProperty('--x', '20px')");
    CHECK(run("t.style.setProperty('--x', '40px')") == 1 && p.is(55, 190, 0x00FFFF) && p.is(35, 190, 0xFFFFFF) && rest() == 0);
    run("a.style.transition = 'left 10s linear'");
    run("a.style.left = '250px'");
    for (int i = 0; i < 4; ++i) p.b.tick_frame(false, 0.016f);
    CHECK(run("") == 1);
}

// What a frame shows is a part of the list of the page
void test_boxes_in_frames() {
    Scrolled p("<body style='background: #ff0'><iframe id=f style='position: absolute; left: 20.4px; top: 30px; width: 200px; height: 100px; border: 2px solid #000; border-radius: 20px' srcdoc=\""
               "<!doctype html><style>body { margin: 0; height: 500px } div { position: absolute; width: 40px; height: 20px }</style>"
               "<div id=a style='left: 0; top: 40px; background: #00f'></div><div style='left: 150px; top: 300px; background: #f0f'></div>"
               "<div style='position: fixed; right: 0; bottom: 30px; background: #0f0'></div><div style='left: 0; top: 400px; width: 300px; background: #800'></div>"
               "<div style='left: 90px; top: 0; background: #888; mix-blend-mode: multiply'></div>\"></iframe>");
    if (!p.b.js_engine().available()) return;
    for (int i = 0; i < 3; ++i) p.b.update();
    const auto run = [&](const std::string& js) {
        p.b.js_engine().eval("{ const w = f.contentWindow, a = w.document.getElementById('a'); " + js + " }");
        p.b.update();
        size_t own = 0;
        for (const MovingLayer& l : p.b.display_list().layers) own += l.own == OwnKind::Moves;
        return own;
    };
    const auto rest = [&] {
        for (int i = 0; i < 12; ++i) p.b.tick_frame(false, 0.05f);
        return run("");
    };
    CHECK(run("") == 0 && p.is(30, 80, 0x0000FF) && p.is(80, 80, 0xFFFF00) && p.is(215, 95, 0x00FF00) && p.is(23, 33, 0xFFFF00) && p.is(215, 125, 0xFFFF00));
    CHECK(p.is(120, 40, 0x888888)); // blended with the frame only, which shows nothing there
    size_t drawn = 0;
    for (const DrawCmd& c : p.b.display_list().cmds) drawn += c.op == DrawOp::FillRect;
    CHECK(drawn <= 6); // without what lies below its window
    run("w.scrollTo(0, 290)");
    CHECK(run("") == 0 && p.is(180, 50, 0xFF00FF) && p.is(215, 95, 0x00FF00) && p.is(30, 80, 0xFFFF00));
    run("w.scrollTo(0, 0)");
    run("w.document.querySelector('[style*=multiply]').remove()");
    p.b.set_on_gpu(true);
    CHECK(run("a.style.left = '10px'") == 0 && rest() == 0);
    run("a.style.left = '20px'");
    CHECK(run("a.style.left = '180px'") == 1 && p.is(205, 80, 0x0000FF) && p.is(225, 80, 0xFFFF00) && p.is(60, 80, 0xFFFF00)); // cut by the window
    CHECK(rest() == 0 && p.is(205, 80, 0x0000FF) && !p.b.has_active_work());
    run("a.style.left = 0; a.style.transform = 'translateX(1px)'");
    CHECK(run("a.style.transform = 'translateX(60px)'") == 1 && p.is(90, 80, 0x0000FF) && p.is(30, 80, 0xFFFF00));
    run("f.style.zoom = 2"); // at 40.8, 60
    CHECK(run("a.style.transform = ''; a.style.left = '20px'") == 1 && p.is(90, 170, 0x0000FF) && p.is(160, 170, 0x0000FF) && p.is(75, 170, 0xFFFF00));
    run("f.style.zoom = 1; a.style.left = 0; f.style.opacity = .5");
    CHECK(rest() == 0);
    run("a.style.transform = 'translateX(30px)'");
    CHECK(run(" a.style.transform = 'translateX(50px)'") == 0 && p.is(90, 80, 0x808080)); // one picture with its effect
}

} // namespace

void run_layer_tests() {
    test_fixed_in_contexts();
    test_order_of_layers();
    test_what_scrolls_over_fixed();
    test_few_layers();
    test_effects_around_layers();
    test_sticky_in_contexts();
    test_changing_filters();
    test_changing_boxes();
    test_changing_places();
    test_boxes_in_frames();
}
