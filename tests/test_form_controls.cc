// Form controls that the system draws. The colors are those of Chromium at the same points.
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"

#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <string>

void record_test_result(bool ok, const char* file, int line, const char* expr);
void run_form_control_tests();

using namespace brwsr;

namespace {

#define CHECK(cond) record_test_result((cond), __FILE__, __LINE__, #cond)

void test_native_controls() {
    Browser b(300, 240, true);
    b.load_html(R"(<!doctype html><style>body { margin: 0; font: 16px Arial; } body > * { position: absolute; margin: 0 } .s { width: 30px; height: 30px } .p { padding: 5px; border: 5px solid #f00; background: #0f0 }</style>
        <input type=checkbox class=s style='left: 0; top: 0'><input type=checkbox class=s checked style='left: 40px; top: 0'><input type=checkbox class=s disabled style='left: 80px; top: 0'>
        <input type=checkbox class=s disabled checked style='left: 120px; top: 0'><input type=checkbox class=s id=half style='left: 160px; top: 0'><input type=checkbox class='s p' checked style='left: 200px; top: 0; accent-color: #f80'>
        <input type=radio class=s style='left: 0; top: 40px'><input type=radio class=s checked style='left: 40px; top: 40px'><input type=radio class=s checked disabled style='left: 80px; top: 40px'>
        <input type=radio class='s p' checked style='left: 120px; top: 40px; width: 50px; accent-color: #0a0'><input type=radio class=p checked id=small style='left: 200px; top: 40px'><div style='left: 240px; top: 40px; accent-color: red'><input type=checkbox class=s checked style='margin: 0'></div>
        <input type=range style='left: 0; top: 80px'><input type=range disabled value=20 style='left: 140px; top: 80px'><input type=range dir=rtl value=20 style='left: 0; top: 100px'><input type=range value=20 style='left: 140px; top: 100px; appearance: none; background: #ff0'>
        <progress value=.5 style='left: 0; top: 120px'></progress><progress value=.5 style='left: 0; top: 140px; background: #ff0'></progress><progress value=.25 dir=rtl style='left: 0; top: 160px; height: 30px; accent-color: #f00'></progress>
        <meter value=.4 style='left: 180px; top: 120px'></meter><meter value=.9 low=.3 high=.8 optimum=.2 style='left: 180px; top: 140px'></meter><meter value=.5 low=.3 high=.8 optimum=.2 style='left: 180px; top: 160px'></meter>
        <select style='left: 0; top: 200px'><option>WWW</select><select style='left: 80px; top: 200px; border: 0; padding: 0; color: #f00'><option>iiii</select>
        <script>half.indeterminate = true</script>)", Url::parse("https://controls.test/"));
    b.update();
    b.render_software();
    struct Point { int x, y, want; };
    static constexpr Point kPoints[] = {
        {0, 15, 0x767676}, {3, 3, 0xffffff}, {41, 3, 0x0075ff}, {52, 21, 0xffffff}, {60, 10, 0xffffff}, {80, 15, 0xd1d1d1}, {95, 15, 0xf8f8f8},
        {121, 3, 0xd1d1d1}, {132, 21, 0xededed}, {175, 15, 0xffffff}, {190, 3, 0xffffff}, {201, 3, 0xff8800}, {212, 21, 0x3b3b3b}, {225, 20, 0xff8800},
        {15, 55, 0xffffff}, {47, 55, 0x0075ff}, {55, 55, 0x0075ff}, {95, 55, 0xd1d1d1}, {87, 55, 0xd1d1d1}, {120, 55, 0xffffff}, {145, 55, 0x00aa00},
        {206, 46, 0x0075ff}, {201, 46, 0xffffff}, {260, 42, 0xff0000}, {20, 88, 0x0075ff}, {20, 84, 0x3b75ba}, {64, 82, 0x0075ff}, {64, 94, 0x0075ff},
        {75, 88, 0xefefef}, {75, 84, 0xb2b2b2}, {145, 88, 0xcbcbcb}, {220, 88, 0xfafafa}, {20, 108, 0xefefef}, {122, 108, 0x0075ff}, {150, 108, 0xffff00},
        {168, 108, 0x0075ff}, {168, 102, 0x0075ff}, {260, 102, 0xffff00}, {40, 128, 0x0075ff}, {40, 124, 0x3b75ba}, {100, 128, 0xefefef}, {40, 148, 0x008000},
        {100, 148, 0x808080}, {20, 175, 0xefefef}, {150, 175, 0xff0000}, {150, 163, 0xffffff}, {190, 128, 0x107c10}, {240, 128, 0xefefef}, {190, 124, 0xcbcbcb},
        {190, 148, 0xd83b01}, {190, 168, 0xffb900}, {47, 207, 0x000000}, {59, 209, 0x767676}, {85, 201, 0xefefef}, {50, 210, 0x000000}, {51, 210, 0x000000},
        {50, 206, 0xffffff}, {103, 209, 0xff0000}, {104, 209, 0xff0000}, {103, 205, 0xefefef},
    };
    for (const Point& p : kPoints) {
        const uint8_t* c = b.software_renderer().pixels() + (static_cast<size_t>(p.y) * 300u + static_cast<size_t>(p.x)) * 4u;
        bool same = true;
        for (int i = 0; i < 3; ++i) same = same && std::abs(c[i] - ((p.want >> (16 - 8 * i)) & 255)) <= 2;
        if (!same) std::fprintf(stderr, "  at %d,%d got: %02x%02x%02x, want: %06x\n", p.x, p.y, c[0], c[1], c[2], static_cast<unsigned>(p.want));
        CHECK(same);
    }
    std::string out, err;
    CHECK(b.js_engine().eval("[...document.querySelectorAll('input, select')].map(e => e.offsetWidth + 'x' + e.offsetHeight).join(' ')", &out, &err) &&
          out == "30x30 30x30 30x30 30x30 30x30 30x30 30x30 30x30 30x30 50x30 13x13 30x30 129x16 129x16 129x16 129x16 60x19 32x17");
    CHECK(b.js_engine().eval("const s = getComputedStyle(small); [s.padding, s.borderTopWidth, s.accentColor, getComputedStyle(document.querySelector('div input')).accentColor].join()", &out, &err) &&
          out == "0px,0px,auto,rgb(255, 0, 0)");
}

// ::after is in the content, which pictures and most controls do not have. As in Chromium
void test_generated_content() {
    static constexpr struct { const char* html; bool shown; } kCases[] = {
        {"<img src='#'>", false}, {"<img src=data:image/png;base64,AAAA>", true}, {"<img>", false}, {"<canvas></canvas>", false}, {"<video></video>", false},
        {"<iframe></iframe>", false}, {"<svg></svg>", false}, {"<object data='#'></object>", false}, {"<input>", false}, {"<input type=button value=v>", false},
        {"<input type=image>", false}, {"<textarea></textarea>", false}, {"<select></select>", false}, {"<input type=checkbox>", true}, {"<input type=radio>", true},
        {"<input type=range>", true}, {"<input type=file>", true}, {"<input type=checkbox style='appearance: none'>", true}, {"<button></button>", true},
        {"<progress></progress>", true}, {"<div></div>", true}, {"<img src='#' id=late>", true},
    };
    static constexpr std::string_view kPicture = "data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNkYPhfDwAChwGA60e6kgAAAABJRU5ErkJggg==";
    std::string body;
    for (const auto& c : kCases) {
        std::string html = c.html;
        if (const size_t at = html.find("'#'"); at != std::string::npos) html.replace(at, 3, kPicture);
        body += html;
    }
    const int height = static_cast<int>(std::size(kCases)) * 40;
    Browser b(60, height, true);
    b.load_html("<!doctype html><style>body{margin:0}body>*{display:block;position:relative;box-sizing:border-box;margin:0;width:60px;height:40px}"
                "body>*::after{content:'';position:absolute;left:0;top:0;width:20px;height:20px;background:red}</style>" + body, Url::parse("https://controls.test/"));
    b.update();
    b.render_software();
    std::string out, err;
    CHECK(b.js_engine().eval("document.getElementById('late').src = 'data:image/png;base64,AAAA'", &out, &err));
    for (int i = 0; i < 3; ++i) b.update();
    b.render_software();
    for (size_t i = 0; i < std::size(kCases); ++i) {
        const uint8_t* c = b.software_renderer().pixels() + ((i * 40u + 8u) * 60u + 8u) * 4u;
        const bool same = (c[0] == 255 && c[1] == 0 && c[2] == 0) == kCases[i].shown;
        if (!same) std::fprintf(stderr, "  %s: %02x%02x%02x\n", kCases[i].html, c[0], c[1], c[2]);
        CHECK(same);
    }
}

std::string shown_texts(Browser& b) {
    std::string out;
    for (const DrawCmd& c : b.display_list().cmds) if (c.op == DrawOp::Text) out += c.text + "|";
    return out;
}

// A file field shows a button, which pages can style, and the name; check boxes and sliders show inline ::before and ::after
void test_fields_with_contents() {
    Browser b(600, 400, true);
    b.load_html(R"_(<!doctype html><style>body{margin:0;font:16px/20px sans-serif}p{margin:0;height:50px}input{margin:0}#b{padding:0 2px}#b,#n{font:13.3333px Arial}#n{position:absolute}
.s::file-selector-button{border:0;background:#0000ff;padding:8px 16px;margin-right:16px}.g::before{content:"BA"}</style>
<p><input type=file id=f><p><input type=file id=m multiple style="width:125px"><p><input type=file class=s id=s><p><input type=file class=g style="width:400px">
<p><input type=checkbox class=g id=c style="margin-right:9px"><input type=checkbox class=g id=d style="appearance:none"><input type=range class=g id=r><b id=n>BA</b>
<p><input type=color id=k value=#00ff00 style="display:block"><input type=range id=q style="border:1px solid">
<style>.e::before,.e::after{content:"";width:20px;height:6px;background:#ff0000}.f::before{content:"";width:30px;height:6px;background:#ff0000}</style><p><input type=range class=e style="width:200px"><p><input type=range class=f dir=rtl style="width:200px">)_", Url::parse("https://controls.test/"));
    b.update();
    b.render_software();
    const std::string texts = shown_texts(b);
    const std::string wanted = "No file chosen|Choose file|N\xE2\x80\xA6n|Choose files|No file chosen|Choose file|BA|No file chosen|Choose file|BA|BA|BA|BA|"; // as painted, buttons last
    CHECK(texts == wanted);
    if (texts != wanted) std::fprintf(stderr, "  got:  %s\n", texts.c_str());
    std::string out, err;
    b.js_engine().eval("const put = (e, ...names) => { const d = new DataTransfer(); for (const n of names) d.items.add(new File(['x'], n)); e.files = d.files };"
                       "put(f, 'report.pdf'); put(s, 'a', 'b', 'c'); put(m, 'x'); m.value = ''; [f.value, s.value, m.value].join()", &out, &err);
    CHECK(out == "C:\\fakepath\\report.pdf,C:\\fakepath\\a,");
    b.update();
    CHECK(shown_texts(b).starts_with("report.pdf|Choose file|N\xE2\x80\xA6n|Choose files|3 files|Choose file|BA|No file chosen|"));
    b.js_engine().eval(R"_((() => { const size = e => e.offsetWidth + 'x' + e.offsetHeight, css = getComputedStyle(s, '::file-selector-button');
        return [size(f), size(m), size(s), size(c), Math.abs(d.getBoundingClientRect().width - n.getBoundingClientRect().width) < .1, size(r), size(k), size(q),
                css.display, css.padding, css.marginRight, css.backgroundColor, CSS.supports('selector(::file-selector-button)')].join(' ') })())_", &out, &err);
    const std::string want = "253x21 125x21 253x31 13x13 true 129x16 50x27 131x18 inline-block 8px 16px 16px rgb(0, 0, 255) true";
    CHECK(out == want);
    if (out != want) std::fprintf(stderr, "  got:  %s\n  want: %s\n", out.c_str(), want.c_str());
    const auto at = [&](int x, int y) {
        const uint8_t* c = b.software_renderer().pixels() + (static_cast<size_t>(y) * 600u + static_cast<size_t>(x)) * 4u;
        return (c[0] << 16) | (c[1] << 8) | c[2];
    };
    CHECK(at(6, 104) == 0x0000ff && at(20, 2) == 0xefefef && at(200, 2) == 0xffffff);
    bool over = false; // what does not fit into the small box is shown beside it
    for (int y = 200; y < 216; ++y) for (int x = 0; x < 18; ++x) over = over || (x > 13 && at(x, y) != at(599, 0));
    CHECK(over);
    int first = 0, last = 0; // the knob is in the middle of what ::before and ::after leave, as in Chromium
    for (int x = 0; x < 200; ++x) if (at(x, 306) == 0xff0000) (x < 100 ? first : last) = x;
    CHECK(first == 19 && last == 199);
    first = 600, last = 0;
    for (int y = 306; y < 400; ++y) for (int x = 0; x < 600; ++x) if (y > 320 && at(x, y) == 0xff0000) first = std::min(first, x), last = std::max(last, x);
    CHECK(first == 170 && last == 199); // from right to left
    CHECK(at(5, 262) == 0x777777 && at(6, 262) == 0x00ff00 && at(43, 262) == 0x00ff00 && at(4, 262) == 0xefefef && at(46, 262) == 0xefefef && at(25, 255) == 0xefefef); // the color as in Chromium
}

} // namespace

void run_form_control_tests() {
    test_native_controls();
    test_generated_content();
    test_fields_with_contents();
}
