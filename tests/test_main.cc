// Automated unit & integration test suite for brwsr
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"
#include "core/color.h"
#include "core/url.h"
#include "css/css.h"
#include "css/style.h"
#include "gfx/font.h"
#include "gfx/image.h"
#include "html/parser.h"
#include "js/js_engine.h"
#include "layout/layout.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

int g_pass = 0, g_fail = 0;

#define CHECK(cond) do { \
    if (cond) { ++g_pass; } \
    else { ++g_fail; std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond); } \
} while (0)

void test_url() {
    using brwsr::Url;
    Url u = Url::parse("https://Example.COM:8443/a/b/../c?x=1#sec");
    CHECK(u.valid);
    CHECK(u.scheme == "https");
    CHECK(u.host == "example.com");
    CHECK(u.port == 8443);
    CHECK(u.path == "/a/c");
    CHECK(u.query == "x=1");
    CHECK(u.fragment == "sec");

    Url r1 = Url::resolve(u, "sub/page.html");
    CHECK(r1.str() == "https://example.com:8443/a/sub/page.html");

    Url r2 = Url::resolve(u, "/root.css");
    CHECK(r2.str() == "https://example.com:8443/root.css");

    Url r3 = Url::resolve(u, "//cdn.example.org/app.js");
    CHECK(r3.str() == "https://cdn.example.org/app.js");

    Url d = Url::parse("data:text/plain;base64,SGVsbG8=");
    CHECK(d.valid && d.scheme == "data");
}

void test_color() {
    using brwsr::Color;
    Color c;
    CHECK(brwsr::parse_css_color("#38bdf8", c) && c == Color::rgb(0x38, 0xbd, 0xf8));
    CHECK(brwsr::parse_css_color("#abc", c) && c == Color::rgb(0xaa, 0xbb, 0xcc));
    CHECK(brwsr::parse_css_color("rgba(10, 20, 30, 0.5)", c) && c.r == 10 && c.g == 20 && c.b == 30 && c.a == 128);
    CHECK(brwsr::parse_css_color("hsl(120, 100%, 50%)", c) && c.r == 0 && c.g == 255 && c.b == 0);
    CHECK(brwsr::parse_css_color("rebeccapurple", c) && c == Color::rgb(102, 51, 153));
}

void test_html_dom() {
    auto doc = brwsr::parse_html(
        "<!doctype html><html><head><title>Gr&ouml;&szlig;e &euro;</title></head>"
        "<body><div id='main' class='a b'><p>One &amp; Two<p>Three<ul><li>X<li>Y</ul></div></body></html>");
    CHECK(doc != nullptr);
    CHECK(doc->title == "Gr\xC3\xB6\xC3\x9F""e \xE2\x82\xAC");
    auto* main = doc->get_element_by_id("main");
    CHECK(main != nullptr);
    CHECK(main->has_class("a") && main->has_class("b") && !main->has_class("c"));
    auto ps = doc->get_elements_by_tag("p");
    CHECK(ps.size() == 2);
    CHECK(ps[0]->text_content() == "One & Two");
    auto lis = doc->get_elements_by_tag("li");
    CHECK(lis.size() == 2);
}

void test_css_cascade() {
    auto doc = brwsr::parse_html(
        "<html><head></head><body>"
        "<div id='box' class='card primary' data-role='hero'><span>Hi</span></div>"
        "</body></html>");
    auto sheet = brwsr::parse_css(R"CSS(
        :root { --accent: #38bdf8; }
        div { color: red; padding: 10px; }
        .card { color: green; }
        #box { color: var(--accent); border-radius: 8px; }
        .card > span { font-weight: bold; }
        @media (min-width: 800px) { #box { width: 400px; } }
    )CSS", 1024.0f, 768.0f);

    auto styles = brwsr::compute_styles(*doc, {sheet}, 1024.0f, 768.0f);
    auto* box = doc->get_element_by_id("box");
    auto* span = brwsr::query_selector(doc->root.get(), ".card > span");
    CHECK(box != nullptr && span != nullptr);
    CHECK(styles[box].color == brwsr::Color::rgb(0x38, 0xbd, 0xf8));
    CHECK(styles[box].border_radius == 8.0f);
    CHECK(styles[box].width.value == 400.0f);
    CHECK(styles[span].font_weight == 700);
}

void test_layout_flex_grid() {
    auto doc = brwsr::parse_html(R"HTML(
        <html><head><style>
            body { margin: 0; }
            .row { display: flex; width: 600px; gap: 20px; }
            .a { flex-grow: 1; height: 40px; }
            .b { flex-grow: 2; height: 40px; }
            .grid { display: grid; width: 620px; grid-template-columns: 1fr 2fr; gap: 20px; }
            .g { height: 50px; }
        </style></head><body>
            <div class="row"><div id="fa" class="a"></div><div id="fb" class="b"></div></div>
            <div class="grid"><div id="ga" class="g"></div><div id="gb" class="g"></div></div>
        </body></html>
    )HTML");
    auto sheet = brwsr::parse_css(doc->get_elements_by_tag("style")[0]->text_content(), 800, 600);
    auto styles = brwsr::compute_styles(*doc, {sheet}, 800, 600);
    brwsr::FontEngine fonts;
    brwsr::ImageCache imgs;
    auto root = brwsr::compute_layout(*doc, styles, fonts, imgs, 800, 600);
    CHECK(root != nullptr);

    auto find_box = [&](const brwsr::LayoutBox* b, const char* id, auto&& self) -> const brwsr::LayoutBox* {
        if (b->node && b->node->is_element() && b->node->id_attr() == id) return b;
        for (const auto& ch : b->children)
            if (auto* f = self(ch.get(), id, self)) return f;
        return nullptr;
    };

    const auto* fa = find_box(root.get(), "fa", find_box);
    const auto* fb = find_box(root.get(), "fb", find_box);
    const auto* ga = find_box(root.get(), "ga", find_box);
    const auto* gb = find_box(root.get(), "gb", find_box);
    CHECK(fa && fb && ga && gb);
    if (fa && fb) {
        CHECK(std::fabs(fa->border_box.w + fb->border_box.w + 20.0f - 600.0f) < 1.0f);
        CHECK(fb->border_box.x > fa->border_box.x + fa->border_box.w);
    }
    if (ga && gb) {
        CHECK(std::fabs(ga->border_box.w - 200.0f) < 1.0f);
        CHECK(std::fabs(gb->border_box.w - 400.0f) < 1.0f);
        CHECK(std::fabs(gb->border_box.x - 220.0f) < 1.0f);
    }
}

void test_png_decoder() {
    // 1x1 red RGBA PNG (69 bytes, standard zlib-compressed IDAT)
    static const uint8_t kRed1x1Png[] = {
        0x89,0x50,0x4E,0x47,0x0D,0x0A,0x1A,0x0A,
        0x00,0x00,0x00,0x0D,0x49,0x48,0x44,0x52,
        0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x01,
        0x08,0x06,0x00,0x00,0x00,0x1F,0x15,0xC4,0x89,
        0x00,0x00,0x00,0x0D,0x49,0x44,0x41,0x54,
        0x78,0x9C,0x63,0xF8,0xCF,0xC0,0xF0,0x1F,0x00,0x05,0x00,0x01,0xFF,
        0x89,0x99,0x3D,0x1D,
        0x00,0x00,0x00,0x00,0x49,0x45,0x4E,0x44,0xAE,0x42,0x60,0x82
    };
    brwsr::Image img;
    CHECK(brwsr::decode_png(kRed1x1Png, sizeof(kRed1x1Png), img));
    CHECK(img.width == 1 && img.height == 1);
    CHECK(img.rgba[0] == 255 && img.rgba[1] == 0 && img.rgba[2] == 0 && img.rgba[3] == 255);
}

void test_js_dom_integration() {
    auto doc = brwsr::parse_html(
        "<html><body><div id='out'>before</div><button id='btn'>Click</button></body></html>");
    brwsr::JsEngine js;
    if (!js.available()) {
        std::printf("  (rivr JS engine disabled in this build, skipping JS tests)\n");
        return;
    }
    js.attach(doc.get(), "about:test", 800, 600);

    std::string res, err;
    bool ok = js.eval(R"JS(
        const out = document.getElementById('out');
        out.textContent = 'updated:' + (6 * 7);
        out.style.backgroundColor = '#10b981';
        out.classList.add('active');

        const child = document.createElement('span');
        child.textContent = 'child-node';
        document.body.appendChild(child);

        let clicks = 0;
        document.getElementById('btn').addEventListener('click', (e) => {
            clicks += 1;
            out.textContent = 'clicked:' + clicks + ':' + e.type;
        });
        out.textContent;
    )JS", &res, &err);
    if (!ok) std::fprintf(stderr, "JS eval error: %s\n", err.c_str());
    CHECK(ok);
    CHECK(res == "updated:42");
    auto* out = doc->get_element_by_id("out");
    CHECK(out && out->text_content() == "updated:42");
    CHECK(out && out->has_class("active"));
    CHECK(out && out->attr("style").find("background-color:#10b981") != std::string_view::npos);
    CHECK(brwsr::query_selector(doc->root.get(), "body > span") != nullptr);

    auto* btn = doc->get_element_by_id("btn");
    CHECK(js.dispatch_event(btn, "click"));
    CHECK(out->text_content() == "clicked:1:click");
}

void test_headless_browser_render() {
    brwsr::Browser b(800, 500, true);
    CHECK(b.navigate("about:home"));
    b.render_software();

    auto* js_el = b.document()->get_element_by_id("js-status");
    CHECK(js_el != nullptr);
    if (js_el) {
        CHECK(js_el->text_content().find("2 + 2 = 4") != std::string::npos);
    }

    const auto& sw = b.software_renderer();
    const uint8_t* px = sw.pixels();
    // Verify framebuffer is not a single flat color (hero box, text, cards rendered)
    int distinct = 0;
    uint32_t first = (static_cast<uint32_t>(px[0]) << 16) | (static_cast<uint32_t>(px[1]) << 8) | px[2];
    for (int i = 0; i < sw.width() * sw.height(); ++i) {
        uint32_t cur = (static_cast<uint32_t>(px[i * 4]) << 16) | (static_cast<uint32_t>(px[i * 4 + 1]) << 8) | px[i * 4 + 2];
        if (cur != first) { ++distinct; break; }
    }
    CHECK(distinct > 0);
}

} // namespace

int main() {
    test_url();
    test_color();
    test_html_dom();
    test_css_cascade();
    test_layout_flex_grid();
    test_png_decoder();
    test_js_dom_integration();
    test_headless_browser_render();

    std::printf("brwsr tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
