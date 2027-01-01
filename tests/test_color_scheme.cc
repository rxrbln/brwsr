// color-scheme, light-dark() and the colors of the system. Colors and values are those of Chromium.
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"

#include <cstdio>
#include <cstdlib>
#include <string>

void record_test_result(bool ok, const char* file, int line, const char* expr);
void run_color_scheme_tests();

using namespace brwsr;

namespace {

#define CHECK(cond) record_test_result((cond), __FILE__, __LINE__, #cond)

struct Page {
    Browser b{440, 180, true};
    explicit Page(const std::string& html) {
        b.load_html("<!doctype html>" + html, Url::parse("https://scheme.test/"));
        b.update();
    }
    bool is(int x, int y, int want) {
        b.update();
        b.render_software();
        const uint8_t* c = b.software_renderer().pixels() + (static_cast<size_t>(y) * 440u + static_cast<size_t>(x)) * 4u;
        bool same = true;
        for (int i = 0; i < 3; ++i) same = same && std::abs(c[i] - ((want >> (16 - 8 * i)) & 255)) <= 2;
        if (!same) std::fprintf(stderr, "  at %d,%d got: %02x%02x%02x, want: %06x\n", x, y, c[0], c[1], c[2], static_cast<unsigned>(want));
        return same;
    }
    bool says(const std::string& js, const std::string& want) {
        std::string out, err;
        if (!b.js_engine().eval(js, &out, &err)) out = "error: " + err;
        if (out != want) std::fprintf(stderr, "  got: %s\n want: %s\n", out.c_str(), want.c_str());
        return out == want;
    }
};

void test_values() {
    Page p("<style>div { background: light-dark(#f00, #0f0); color: light-dark(#00f, #ff0) }</style><div id=a></div>"
           "<div id=b style='color-scheme: dark'><div id=b1></div><div id=b2 style='color-scheme: light'></div></div>"
           "<div id=h style='--x: light-dark(#111, #222); color: var(--x)'><p id=h1 style='color: var(--x); color-scheme: dark'>x</p></div>"
           "<div id=i style='color-scheme: dark; border: 1px solid; background: canvas; color: canvastext'><input id=i1><button id=i2>x</button><a id=i3 href=x>x</a><p id=i4 style='all: initial; color-scheme: dark'></p></div><p id=j style='color-scheme: dark'>t</p>"
           "<script>const c = e => { const s = getComputedStyle(e); return [s.colorScheme, s.color, s.backgroundColor, s.borderTopColor].join(' ').replace(/rgba?|, /g, m => m == ', ' ? ',' : '') },"
           " v = t => { a.style.colorScheme = ''; a.style.colorScheme = t; return a.style.colorScheme + '/' + getComputedStyle(a).colorScheme + '/' + (getComputedStyle(a).color == 'rgb(255, 255, 0)') }</script>");
    CHECK(p.says("c(a)", "normal (0,0,255) (255,0,0) (0,0,255)"));
    CHECK(p.says("c(b1)", "dark (255,255,0) (0,255,0) (255,255,0)") && p.says("c(b2)", "light (0,0,255) (255,0,0) (0,0,255)"));
    CHECK(p.says("getComputedStyle(h).color + getComputedStyle(h1).color", "rgb(17, 17, 17)rgb(34, 34, 34)"));
    CHECK(p.says("c(i)", "dark (255,255,255) (18,18,18) (255,255,255)") && p.says("c(i1)", "dark (255,255,255) (59,59,59) (133,133,133)"));
    CHECK(p.says("c(i2)", "dark (255,255,255) (107,107,107) (255,255,255)") && p.says("c(i3)", "dark (158,158,255) (0,0,0,0) (158,158,255)"));
    CHECK(p.says("getComputedStyle(i4).color + getComputedStyle(j).color", "rgb(255, 255, 255)rgb(0, 0, 0)")); // what is inherited stays
    CHECK(p.says("['light dark', 'only dark', 'dark light', 'foo dark', 'foo', 'light only', 'only light', 'Dark'].map(v).join()",
                 "light dark/light dark/false,dark only/dark only/true,dark light/dark light/false,foo dark/foo dark/true,foo/foo/false,light only/light only/false,light only/light only/false,dark/dark/true"));
    CHECK(p.says("['only', 'normal dark', 'dark dark', 'only dark light', 'initial', '1px'].map(v).join()",
                 "/normal/false,/normal/false,dark dark/dark dark/true,dark light only/dark light only/false,initial/normal/false,/normal/false"));
    CHECK(p.says("CSS.supports('color-scheme', 'dark') + ',' + CSS.supports('color-scheme: only') + ',' + CSS.supports('color: light-dark(red, 1px)')", "true,false,false"));
}

void test_page_scheme() {
    Page p("<head><meta name=color-scheme content='bad!'><meta id=m name=color-scheme content=dark></head><body><p id=q>x</p>");
    CHECK(p.is(300, 150, 0x121212) && p.says("getComputedStyle(q).color + getComputedStyle(q).colorScheme + matchMedia('(prefers-color-scheme: dark)').matches", "rgb(255, 255, 255)normalfalse"));
    CHECK(p.says("m.content = 'light dark'; getComputedStyle(q).color", "rgb(0, 0, 0)") && p.is(300, 150, 0xFFFFFF));
    CHECK(p.says("document.documentElement.style.colorScheme = 'dark'; getComputedStyle(q).color", "rgb(255, 255, 255)") && p.is(300, 150, 0x121212));
}

void test_painting() {
    Page p("<html style='color-scheme: dark'><style>body { margin: 0 } body > * { position: absolute; margin: 0 } iframe { top: 70px; width: 30px; height: 40px; border: 0 }</style><body>"
           "<input type=checkbox style='left: 10px; top: 10px'><input type=checkbox checked style='left: 30px; top: 10px'><input type=checkbox disabled style='left: 90px; top: 10px'>"
           "<input type=range style='left: 10px; top: 40px; width: 100px'><progress value=.5 style='left: 130px; top: 40px; width: 100px; height: 16px'></progress><meter value=.5 style='left: 250px; top: 40px; width: 100px; height: 16px'></meter>"
           "<button style='left: 10px; top: 100px; width: 60px; height: 24px'></button><button disabled style='left: 80px; top: 100px; width: 60px; height: 24px'></button><input style='left: 150px; top: 100px; width: 60px; height: 20px'>"
           "<select style='left: 230px; top: 100px; width: 60px; height: 24px'></select><svg style='left: 10px; top: 70px' width=60 height=20 fill='light-dark(#f00, #0f0)'><rect width=20 height=20 /><rect x=20 width=20 height=20 style='fill: light-dark(#f00, #00f)'/><rect x=40 width=20 height=20 fill=canvastext /></svg>"
           "<iframe srcdoc=x style='left: 300px'></iframe><iframe srcdoc='<html style=color-scheme:dark>x' style='left: 340px'></iframe><iframe srcdoc=x style='left: 380px; color-scheme: light'></iframe>");
    CHECK(p.is(16, 16, 0x3B3B3B) && p.is(10, 16, 0x858585) && p.is(41, 20, 0x99C8FF) && p.is(96, 16, 0x3B3B3B) && p.is(90, 16, 0x626262));
    CHECK(p.is(30, 48, 0x99C8FF) && p.is(90, 48, 0x3B3B3B) && p.is(150, 48, 0x99C8FF) && p.is(200, 48, 0x3B3B3B) && p.is(200, 44, 0x858585) && p.is(270, 48, 0x74B374));
    CHECK(p.is(40, 112, 0x6B6B6B) && p.is(40, 100, 0x6B6B6B) && p.is(110, 112, 0x363636) && p.is(180, 112, 0x3B3B3B) && p.is(180, 100, 0x858585) && p.is(250, 112, 0x3B3B3B));
    CHECK(p.is(20, 80, 0x00FF00) && p.is(40, 80, 0x0000FF) && p.is(60, 80, 0xFFFFFF));
    CHECK(p.is(325, 105, 0xFFFFFF) && p.is(365, 105, 0x121212) && p.is(405, 105, 0x121212)); // only a frame of another scheme hides what is below
}

} // namespace

void run_color_scheme_tests() {
    test_values();
    test_page_scheme();
    test_painting();
}
