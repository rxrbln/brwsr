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
    size_t left = 2;
    for (int i = 0; i < 40; ++i) {
        p.b.js_engine().eval("document.body.style.color = 'rgb(0,0," + std::to_string(i + 1) + ")'; document.body.style.outlineColor = document.body.style.color; f.style.borderTopColor = document.body.style.color");
        p.b.update();
        left = p.b.display_list().layers.size();
    }
    CHECK(left == 0 && p.is(100, 40, 0xFFFF00)); // it does not change any more
    Scrolled g(page("opacity: .5")); // a group stays whole
    g.b.set_on_gpu(true);
    for (const char* f : {"brightness(.8)", "brightness(.6)", "brightness(.5)"}) CHECK(set(g.b, f) == 0);
    CHECK(g.is(100, 40, 0x8080C0));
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
}
