// Shadows, outlines and the fill of text. Colors and values are those of Chromium.
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"

#include <cstdio>
#include <cstdlib>
#include <string>

void record_test_result(bool ok, const char* file, int line, const char* expr);
void run_text_paint_tests();

using namespace brwsr;

namespace {

#define CHECK(cond) record_test_result((cond), __FILE__, __LINE__, #cond)

struct Page {
    Browser b{300, 160, true};
    explicit Page(const std::string& html) {
        b.load_html("<!doctype html>" + html, Url::parse("https://ink.test/"));
        b.update();
    }
    bool is(int x, int y, int want, int off = 2) {
        b.update();
        b.render_software();
        const uint8_t* c = b.software_renderer().pixels() + (static_cast<size_t>(y) * 300u + static_cast<size_t>(x)) * 4u;
        bool same = true;
        for (int i = 0; i < 3; ++i) same = same && std::abs(c[i] - ((want >> (16 - 8 * i)) & 255)) <= off;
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

// A full block is a rectangle of 25 x 48 pixels here
void test_ink() {
    Page p("<style>body { margin: 0; font: 40px/40px monospace; color: #00f } div { position: absolute; height: 40px }</style>"
           "<div id=a style='left: 10px; top: 10px; text-shadow: 30px 10px #f00, 60px 20px'>█</div><div style='left: 120px; top: 10px; color: #0f0; text-shadow: 40px 0 20px #f00'>█</div>"
           "<div style='left: 10px; top: 80px; -webkit-text-stroke: 6px #f00'>█</div><div style='left: 60px; top: 80px; -webkit-text-stroke: 6px #f00; paint-order: stroke'>█</div>"
           "<div style='left: 110px; top: 80px; -webkit-text-fill-color: #0f0; -webkit-text-stroke: 6px'>█<b style='color: #f00; -webkit-text-fill-color: currentcolor'>█</b></div>"
           "<div style='left: 180px; top: 80px; -webkit-text-fill-color: transparent; -webkit-text-stroke: 2px; letter-spacing: 10px'>██</div>");
    CHECK(p.is(20, 30, 0x0000FF) && p.is(50, 30, 0xFF0000) && p.is(80, 40, 0x0000FF) && p.is(50, 12, 0xFFFFFF));
    CHECK(p.is(130, 30, 0x00FF00) && p.is(172, 30, 0xFF3434, 12) && p.is(150, 30, 0xFFD3D3, 12) && p.is(212, 30, 0xFFFFFF, 3));
    CHECK(p.is(9, 100, 0xFF0000) && p.is(20, 100, 0x0000FF) && p.is(34, 100, 0xFF0000) && p.is(40, 100, 0xFFFFFF));
    CHECK(p.is(58, 100, 0xFF0000) && p.is(61, 100, 0x0000FF) && p.is(86, 100, 0xFF0000));
    CHECK(p.is(109, 100, 0x0000FF) && p.is(120, 100, 0x00FF00) && p.is(134, 100, 0xFF0000) && p.is(145, 100, 0xFF0000));
    CHECK(p.is(179, 100, 0x0000FF) && p.is(190, 100, 0xFFFFFF) && p.is(213, 100, 0x0000FF) && p.is(225, 100, 0xFFFFFF));
    // Another shadow without another layout
    CHECK(p.says("a.style.textShadow = '30px 10px #0f0'", "30px 10px #0f0") && p.is(50, 30, 0x00FF00) && p.is(80, 40, 0xFFFFFF));
}

void test_ink_values() {
    Page p("<div id=a style='color: #00f; font-size: 16px; text-shadow: 1px 2px 3px red, currentcolor -1px 0; -webkit-text-stroke: 2px; -webkit-text-fill-color: lime'><b id=b style='color: red'></b></div>"
           "<script>const s = (e, p) => getComputedStyle(e)[p], t = v => { b.style.cssText = 'color: red;' + v; return s(b, 'textShadow') + '/' + s(b, 'webkitTextStroke') }</script>");
    CHECK(p.says("s(a, 'textShadow')", "rgb(255, 0, 0) 1px 2px 3px, rgb(0, 0, 255) -1px 0px 0px"));
    CHECK(p.says("s(b, 'textShadow')", "rgb(255, 0, 0) 1px 2px 3px, rgb(255, 0, 0) -1px 0px 0px"));
    CHECK(p.says("[s(a, 'color'), s(b, 'color'), s(b, 'webkitTextFillColor'), s(b, 'webkitTextStrokeColor'), s(b, 'webkitTextStrokeWidth')].join()", "rgb(0, 0, 255),rgb(255, 0, 0),rgb(0, 255, 0),rgb(255, 0, 0),2px"));
    CHECK(p.says("t('text-shadow: none; -webkit-text-stroke: 1em red')", "none/16px rgb(255, 0, 0)") && p.says("t('text-shadow: lime 1em 1px; -webkit-text-stroke: lime')", "rgb(0, 255, 0) 16px 1px 0px/0px rgb(0, 255, 0)"));
    CHECK(p.says("a.style.textShadow = ''; ['1px', '1px 2px 3px 4px red', 'inset 1px 1px', '1px 1px -1px', '1px 1px red lime'].map(v => t('text-shadow:' + v + ';-webkit-text-stroke: -1px')).join()",
                 "none/2px rgb(255, 0, 0),none/2px rgb(255, 0, 0),none/2px rgb(255, 0, 0),none/2px rgb(255, 0, 0),none/2px rgb(255, 0, 0)"));
    CHECK(p.says("t('-webkit-text-stroke: initial; text-shadow: 1px 1px; text-shadow: inherit')", "none/0px rgb(255, 0, 0)"));
}

} // namespace

void run_text_paint_tests() {
    test_ink();
    test_ink_values();
}
