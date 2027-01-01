// Shadows, outlines and the fill of text. Colors and values are those of Chromium.
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"

#include <algorithm>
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

// The red pixels from x0 to x1 in a row, as ranges
std::string reds(Page& p, int y, int x0, int x1) {
    p.b.update();
    p.b.render_software();
    std::string out;
    int from = -1;
    for (int x = x0; x <= x1; ++x) {
        const uint8_t* c = p.b.software_renderer().pixels() + (static_cast<size_t>(y) * 300u + static_cast<size_t>(std::min(x, 299))) * 4u;
        const bool red = x < x1 && c[0] > 200 && c[1] < 120 && c[2] < 120;
        if (red && from < 0) from = x;
        if (red || from < 0) continue;
        out += (out.empty() ? "" : " ") + std::to_string(from) + "-" + std::to_string(x);
        from = -1;
    }
    return out;
}

void test_lines() {
    Page p("<style>body { margin: 0; color: #00f } div { position: absolute; left: 10px; font: 40px/40px monospace; height: 40px; text-decoration: underline #f00 } b { font-weight: 400 }</style>"
           "<div style='top: 0'>a<b>g</b>a</div><div style='left: 110px; top: 0; text-decoration-skip-ink: none'>aga</div><div style='left: 210px; top: 14px; text-decoration: overline double #f00'>aa</div>"
           "<div style='top: 50px; text-decoration: dotted underline #f00'>aaa</div><div style='left: 110px; top: 50px; text-decoration: dashed underline #f00'>aaa</div><div style='left: 210px; top: 50px; text-decoration: wavy underline #f00'>aaa</div>"
           "<div style='top: 100px; text-decoration: double line-through #f00'>███</div><div style='left: 110px; top: 100px; text-decoration: underline #f00 20px; text-underline-offset: -20px'>██</div>"
           "<div id=o style='left: 210px; top: 100px; text-decoration: overline underline line-through #f00'>aaa</div>");
    const struct { int y, x0; const char* want; } kRows[] = {
        {35, 0, ""}, {36, 0, "10-35 58-82"}, {39, 0, "10-35 58-82"}, {40, 0, ""}, {37, 100, "110-150 154-182"}, // around the descender, and below the text
        {1, 200, ""}, {2, 200, "210-258"}, {5, 200, "210-258"}, {6, 200, ""}, {7, 200, "210-258"}, {10, 200, "210-258"}, {11, 200, ""},
        {85, 0, ""}, {88, 0, "10-14 18-21 25-29 33-37 40-44 48-52 55-59 63-67 71-74 78-82"}, {90, 0, ""},
        {85, 100, ""}, {86, 100, "110-118 123-131 136-144 148-156 161-169 174-182"}, {89, 100, "110-118 123-131 136-144 148-156 161-169 174-182"}, {90, 100, ""},
        {119, 0, ""}, {120, 0, "10-82"}, {123, 0, "10-82"}, {124, 0, ""}, {125, 0, "10-82"}, {128, 0, "10-82"}, {129, 0, ""}, // above the text
        {110, 100, ""}, {120, 100, ""}, {130, 100, ""}, {122, 200, "210-282"}, {136, 200, "210-282"}};
    for (const auto& r : kRows) {
        const std::string got = reds(p, r.y, r.x0, r.x0 + 100);
        if (got != r.want) std::fprintf(stderr, "  row %d from %d got: %s\n", r.y, r.x0, got.c_str());
        CHECK(got == r.want);
    }
    // The wave goes up and down, and its edges are soft
    CHECK(p.is(224, 86, 0xFF0000, 60) && p.is(243, 86, 0xFF0000, 60) && p.is(233, 86, 0xFFFFFF) && p.is(218, 92, 0xFF0000, 60) && p.is(224, 92, 0xFFFFFF, 60));
    // Another style without another layout
    CHECK(p.says("o.style.textDecorationLine = 'overline'; o.style.textDecorationStyle = 'double'", "double") && reds(p, 122, 200, 300).empty() && reds(p, 136, 200, 300).empty());
}

void test_line_values() {
    Page p("<p id=t></p>");
    const struct { const char *set, *kept, *used; } kValues[] = {
        {"overline underline", "underline overline", "underline overline rgb(0, 0, 0)"}, {"underline underline", "", "rgb(0, 0, 0)"}, {"none underline", "", "rgb(0, 0, 0)"},
        {"wavy", "wavy", "wavy rgb(0, 0, 0)"}, {"underline solid wavy", "", "rgb(0, 0, 0)"}, {"underline dotted red 2px", "underline 2px dotted red", "underline 2px dotted rgb(255, 0, 0)"}};
    for (const auto& v : kValues) {
        const std::string js = std::string("t.style.textDecoration = ''; t.style.textDecoration = '") + v.set + "'; ";
        CHECK(p.says(js + "String(t.style.textDecoration !== '')", *v.kept ? "true" : "false"));
        CHECK(p.says("getComputedStyle(t).textDecoration", v.used));
    }
    CHECK(p.says("t.style.cssText = 'text-decoration: overline double; text-decoration-skip-ink: none'; const s = getComputedStyle(t); [s.textDecorationLine, s.textDecorationStyle, s.textDecorationSkipInk, s.textDecorationThickness].join()",
                 "overline,double,none,auto"));
    CHECK(p.says("['-style: wobbly', '-skip-ink: some', '-line: blink none', '-style: dashed', '-skip-ink: all', '-line: overline line-through'].map(d => CSS.supports('text-decoration' + d)).join()", "false,false,false,true,false,true"));
}

// Each space is wider, in the layout as in the painting; the places are those of Chromium
void test_word_spacing() {
    Page p("<style>body { margin: 0; color: #f00; font: 40px/40px monospace; word-spacing: 10px } div, svg { position: absolute; left: 10px }</style>"
           "<div id=a>█ █ █</div><div id=b style='top: 50px; letter-spacing: 2px'>█&nbsp;█</div><div id=c style='top: 100px; word-spacing: -.25em'>█<i style='word-spacing: normal'> </i>█</div>"
           "<div id=d style='top: 100px; left: 90px; word-spacing: -.25em'>█ █</div><svg style='left: 180px; top: 90px' width=120 height=60 fill=red><text y=40>█ █</text></svg>"
           "<input id=e style='left: 180px; top: 10px; position: absolute; width: 110px; height: 50px; padding: 0; border: 0; font: inherit; color: red; background: none; word-spacing: 20px' value='█ █'>");
    const struct { int y, x0, x1; const char* want; } kRows[] = {{20, 0, 170, "10-34 68-92 126-150"}, {70, 0, 170, "10-34 72-96"}, {120, 0, 85, "10-34 58-82"},
                                                               {120, 85, 170, "90-114 128-152"}, {120, 175, 300, "180-204 238-262"}, {30, 175, 300, "180-204 248-272"}};
    for (const auto& r : kRows) {
        const std::string got = reds(p, r.y, r.x0, r.x1);
        if (got != r.want) std::fprintf(stderr, "  row %d from %d got: %s\n", r.y, r.x0, got.c_str());
        CHECK(got == r.want);
    }
    CHECK(p.says("[a, b, c, d, e].map(e => Math.round(e.getBoundingClientRect().width) + ' ' + getComputedStyle(e).wordSpacing).join()", "140 10px,88 10px,72 -10px,62 -10px,110 20px"));
    CHECK(p.says("['x', '10%', 'normal', '1em'].map(v => CSS.supports('word-spacing', v)).join()", "false,false,true,true"));
}

// Tabs go to the next stop, counted from the edge of the field; the places are those of Chromium
void test_tabs_in_fields() {
    Page p("<style>body { margin: 0 } textarea, input { position: absolute; left: 0; box-sizing: border-box; border: 0; padding: 0; font: 16px/20px monospace; width: 150px; height: 40px; resize: none; overflow: hidden; color: #f00 }</style>"
           "<textarea id=a style='width: 300px'>█\t█\n█\t█\t\t█</textarea><textarea style='top: 40px; tab-size: 5'>\t█\n██\t█</textarea><textarea style='top: 40px; left: 150px; tab-size: 50px; text-align: center'>█\t█</textarea>"
           "<input style='top: 80px; height: 20px' value='█\t█'><textarea style='top: 100px; width: 100px'>█\t████\t█</textarea><textarea style='top: 100px; left: 150px; text-indent: 20px'>█\t█</textarea>");
    const struct { int y, x0, x1; const char* want; } kRows[] = {{10, 0, 300, "0-10 77-87"}, {30, 0, 300, "0-10 77-87 231-241"}, {50, 0, 150, "48-58"}, {70, 0, 150, "0-20 48-58"}, {50, 150, 300, "195-205 245-255"},
                                                               {90, 0, 150, "0-10 77-87"}, {110, 0, 100, "0-10"}, {130, 0, 100, "0-39 77-87"}, {110, 150, 300, "170-180 227-237"}};
    for (const auto& r : kRows) {
        const std::string got = reds(p, r.y, r.x0, r.x1);
        if (got != r.want) std::fprintf(stderr, "  tabs in row %d from %d got: %s\n", r.y, r.x0, got.c_str());
        CHECK(got == r.want);
    }
    // A click finds the characters behind a tab, and the caret stands there
    const Node* a = p.b.document()->get_element_by_id("a");
    p.b.click_at(78, 10);
    CHECK(p.b.document() && a && a->caret == 4);
}

// The lines of an inline element have one background, with corners at its ends. The places are those of Chromium
void test_sliced_background() {
    Page p("<style>body { margin: 0; width: 100px; font: 20px/40px monospace } i { display: inline-block; width: 80px; height: 10px }"
           "a { border-radius: 10px; padding-right: 10px; background: linear-gradient(#0f0, #0f0) right / 10px 100% no-repeat, linear-gradient(90deg, #f00 120px, #00f 120px) }</style><a><i></i> <i></i> <i></i></a>");
    CHECK(p.is(1, 9, 0xFFFFFF) && p.is(40, 20, 0xFF0000) && p.is(78, 10, 0xFF0000) && p.is(78, 20, 0xFF0000) && p.is(82, 20, 0xFFFFFF));
    CHECK(p.is(1, 50, 0xFF0000) && p.is(37, 60, 0xFF0000) && p.is(42, 60, 0x0000FF) && p.is(78, 50, 0x0000FF) && p.is(82, 60, 0xFFFFFF));
    CHECK(p.is(1, 90, 0x0000FF) && p.is(78, 100, 0x0000FF) && p.is(82, 100, 0x00FF00) && p.is(88, 100, 0x00FF00) && p.is(88, 89, 0xFFFFFF) && p.is(92, 100, 0xFFFFFF));
}

} // namespace

void run_text_paint_tests() {
    test_ink();
    test_ink_values();
    test_lines();
    test_line_values();
    test_word_spacing();
    test_tabs_in_fields();
    test_sliced_background();
}
