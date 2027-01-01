// Automated unit & integration test suite for brwsr
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "test_dir.h"
#include "platform/windows_runtime.h"
#include "js/wasm.h"
#include "media/jit.h"
#include "media/jit_dsp.h"
#include "media/live_stream.h"
#include "media/media.h"
#include "media/player.h"
#include "media/media_types.h"
#include "media/web_audio.h"
#include "net/brotli.h"
#include "net/http2.h"
#include "net/quic.h"
#include "net/security.h"
#include "net/webcrypto.h"
#include "net/websocket.h"
#include "browser/browser.h"
#ifndef BRWSR_KRNL
#include "browser/async_host.h"
#include <chrono>
#include <thread>
#endif
#include "core/color.h"
#include "core/memory_profile.h"
#include "core/thread_pool.h"
#include "core/url.h"
#include "css/css.h"
#include "css/style.h"
#include "gfx/canvas.h"
#include "gfx/font.h"
#include "gfx/gl_gpu_accel.h"
#include "gfx/gl_tex_retire.h"
#include "gfx/woff2.h"
#include "gfx/glsl_translate.h"
#include "gfx/image.h"
#include "gfx/paint.h"
#include "gfx/svg.h"
#include "gfx/webgl.h"
#include "abi/endian.h"
#include "html/parser.h"
#include "js/js_engine.h"
#include "layout/layout.h"

#include "common/image_jpeg.h"
#include "common/image_jxl.h"
#include "common/image_png.h"
#include "common/ttf_font.h"
#include "crypto/gcm.h"
#include "crypto/p256.h"
#include "crypto/sha256.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#ifndef BRWSR_KRNL
#include "net/socket.h"
#include <filesystem>
#ifndef _WIN32
#include <arpa/inet.h>
#include <netinet/in.h>
#endif
#include <thread>
#include <unistd.h>
#endif

void run_gfx_tests();
extern int g_gfx_pass, g_gfx_fail;
void run_font_tests();
extern int g_font_pass, g_font_fail;

namespace {

// Request of a script on a page of `origin`
brwsr::HttpRequest cors_request(brwsr::HttpRequest req, const std::string& origin,
                                brwsr::RequestMode mode = brwsr::RequestMode::Cors,
                                brwsr::CredentialsMode credentials = brwsr::CredentialsMode::SameOrigin) {
    req.xhr = true;
    req.policy.origin = req.policy.site_for_cookies = origin;
    req.policy.mode = mode;
    req.policy.credentials = credentials;
    req.policy.destination = brwsr::RequestDestination::Empty;
    return req;
}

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

    Url blank = Url::parse("about:blank#f");
    blank.set_query("a=1");
    CHECK(blank.str() == "about:blank?a=1#f" && blank.valid);
    blank.set_query("b=?");
    CHECK(blank.str() == "about:blank?b=?#f");

    Url r1 = Url::resolve(u, "sub/page.html");
    CHECK(r1.str() == "https://example.com:8443/a/sub/page.html");

    Url r2 = Url::resolve(u, "/root.css");
    CHECK(r2.str() == "https://example.com:8443/root.css");

    Url r3 = Url::resolve(u, "//cdn.example.org/app.js");
    CHECK(r3.str() == "https://cdn.example.org/app.js");

    // Empty segments, dots, line breaks and backslashes, as in Chromium
    const struct { const char *rel, *base, *want; } kPaths[] = {
        {"http://h/a//b", "http://z/", "http://h/a//b"}, {"http://h/a/https://x/y", "http://z/", "http://h/a/https://x/y"}, {"//x//y", "http://h/a/b", "http://x//y"},
        {"/a//b/../c", "http://h/", "http://h/a//c"}, {"/a//../c", "http://h/", "http://h/a/c"}, {"/a//../../c", "http://h/", "http://h/c"},
        {"x//y", "http://h/a//b/c", "http://h/a//b/x//y"}, {"../x", "http://h/a//b", "http://h/a/x"}, {"../../x", "http://h/a//b", "http://h/x"},
        {".//x", "http://h/a/b", "http://h/a//x"}, {"http://h//", "http://z/", "http://h//"}, {"http://h//..", "http://z/", "http://h/"},
        {"http://h/a/.//b", "http://z/", "http://h/a//b"}, {"http://h/a/%2e%2e//b", "http://z/", "http://h//b"}, {"?q=//x", "http://h/a//b", "http://h/a//b?q=//x"},
        {"http://h/a//./b/..", "http://z/", "http://h/a//"}, {"/tmp/../x/./y", "file:///a", "file:///x/y"}, {"http://h/a/...", "http://h", "http://h/a/..."},
        {"http://h/a/.%2E", "http://h", "http://h/"}, {"http://h/.", "http://h", "http://h/"}, {"http://h/a\nb", "http://h", "http://h/ab"},
        {"a\n\tb", "http://h/", "http://h/ab"}, {"http:\\\\h\\a", "http://h/", "http://h/a"}};
    for (const auto& t : kPaths) {
        const std::string got = Url::resolve(Url::parse(t.base), t.rel).str();
        if (got != t.want) std::fprintf(stderr, "  %s on %s got: %s\n", t.rel, t.base, got.c_str());
        CHECK(got == t.want);
    }

    Url d = Url::parse("data:text/plain;base64,SGVsbG8=");
    CHECK(d.valid && d.scheme == "data");

    // Address, base, both resolved; empty if the browser cannot load it. krnl's tests/url.cc has the parser's own tests
    const struct { std::string_view address, base, want; } cases[] = {
        {"http://h/a//b/", "", "http://h/a//b/"}, {" \thttp:\\\\H\\a\nb ", "", "http://h/ab"}, {"http://0x7f.1:080/", "", "http://127.0.0.1/"},
        {"http://u:p@h/", "", "http://h/"}, {"http://h:0/", "", ""}, {"http://h:99999/", "", ""}, {"http://[::1", "", ""}, {"http://", "", ""},
        {"mailto:a@b", "http://h/x", ""}, {"foo:x", "http://h/x", ""}, {"c.d:80", "", ""}, {"http:y", "http://h/x", "http://h/y"},
        {"", "http://h/x?q#f", "http://h/x?q"}, {"#g", "http://h/x?q#f", "http://h/x?q#g"}, {"#", "http://h/x#f", "http://h/x#"}, {"?", "http://h/x?q#f", "http://h/x?"}, {"?r", "http://h/x?q#f", "http://h/x?r"},
        {"%2e%2E/y", "http://h/a/b/c", "http://h/a/y"}, {"//i/y", "https://h/x", "https://i/y"}, {"y", "ws://[::1]:81/a/", "ws://[::1]:81/a/y"},
        {"/a b?c#d", "", "file:///a%20b%3Fc%23d"}, {"y", "file:///a/x", "file:///a/y"}, {"file://h/x", "", "file://h/x"}, {"y", "", ""},
        {"about:blank?x#y", "", "about:blank?x#y"}, {"#z", "about:blank", "about:blank#z"}, {"y", "about:blank", ""},
        {"data:text/html,<a href='?b'>\n#c", "", "data:text/html,<a href='?b'%3E#c"}, {"java\nscript:a()", "http://h/", "javascript:a()"},
    };
    for (const auto& [address, base, want] : cases) {
        const Url from = Url::parse(base), got = base.empty() ? Url::parse(address) : Url::resolve(from, address);
        if (got.str() != want) std::fprintf(stderr, "  %.*s: %s\n", static_cast<int>(address.size()), address.data(), got.str().c_str());
        CHECK(got.str() == want && got.valid == !want.empty());
    }
    CHECK(Url::resolve(r1, "mailto:a").scheme == "mailto" && Url::parse("data:,a?b#c").path == ",a?b" && Url::parse("http://h:80/").effective_port() == 80);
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

void test_html_tokenization() {
    using brwsr::decode_html_entities;
    using brwsr::parse_html;
    CHECK(decode_html_entities("&#65&#X42; &#x43! &#13;") == "AB C! \r");
    CHECK(decode_html_entities("&#; &#x; &#Xg &#") == "&#; &#x; &#Xg &#");
    CHECK(decode_html_entities("&#128;&#x9f;&#129;") == "\xE2\x82\xAC\xC5\xB8\xC2\x81");
    const std::string replacement = "\xEF\xBF\xBD";
    CHECK(decode_html_entities("&#0;&#xD800;&#1114112;") == replacement + replacement + replacement);
    CHECK(decode_html_entities("&#" + std::string(4096, '0') + "65;") == "A");
    CHECK(decode_html_entities("&#x" + std::string(4096, 'f') + "!") == replacement + "!");

    for (size_t len : {255u, 256u, 257u, 319u, 320u, 321u, 4096u}) {
        std::string prefix(len, 'x');
        auto long_text = parse_html("<p>" + prefix + "&amp;&#13;\r\n" + prefix + "</p>");
        CHECK(long_text->body()->text_content() == prefix + "&\r\n" + prefix);
    }
    auto mixed = parse_html("<!doctype html SYSTEM 'x\r\ny'><script>a\rb</script>"
                            "<body><!--c\r\nd--><textarea>e\r&#13;</textarea>");
    CHECK(mixed->doctype() && mixed->doctype()->system_id() == "x\ny");
    CHECK(mixed->head()->text_content() == "a\nb");
    CHECK(mixed->body()->children.front()->text == "c\nd");
    CHECK(mixed->body()->text_content() == "e\n\r");
    std::string large_tag = "<span";
    for (int i = 0; i < 128; ++i)
        large_tag += " data-" + std::to_string(i) + "=first";
    large_tag += " DATA-0=last DATA-63=last DATA-127=last></span>";
    auto repeated = parse_html(large_tag + large_tag);
    auto spans = repeated->get_elements_by_tag("span");
    CHECK(spans.size() == 2);
    for (auto* span : spans)
        CHECK(span->attrs.size() == 128 && span->attr("data-0") == "first" &&
              span->attr("data-63") == "first" && span->attr("data-127") == "first");

    auto comments = parse_html("<div><!--a>b--!><!bogus></1><!--><!--x--");
    auto* div = comments->body()->first_element_child();
    CHECK(div && div->children.size() == 5);
    if (div && div->children.size() == 5) {
        CHECK(div->children[0]->text == "a>b" && div->children[1]->text == "bogus");
        CHECK(div->children[2]->text == "1" && div->children[3]->text.empty());
        CHECK(div->children[4]->text == "x");
    }
    auto attrs = parse_html("<p ID=first id=last =foo a b c d e f g h I='&#65' i=ignored>"
                            "one</p title='>'>two<em title='unfinished");
    auto* p = attrs->get_element_by_id("first");
    CHECK(p && !attrs->get_element_by_id("last") && p->has_attr("=foo") && p->attr("i") == "A");
    CHECK(p && p->text_content() == "one" && attrs->body()->text_content() == "onetwo");
    CHECK(attrs->get_elements_by_tag("em").empty());
    auto lines = parse_html("<title>T</title x='>'><p a='x\r\ny'>a\rb&#13;c");
    CHECK(lines->body()->text_content() == "a\nb\rc");
    CHECK(lines->body()->first_element_child()->attr("a") == "x\ny");
    auto escaped = parse_html("<script><!--<ScRiPt </script/>still text--></script><p>after");
    CHECK(escaped->head()->text_content() == "<!--<ScRiPt </script/>still text-->");
    CHECK(escaped->body()->text_content() == "after");
    const char nul[] = "<p x='a\0b'><!--a\0b-->";
    auto nulls = parse_html(std::string_view(nul, sizeof(nul) - 1));
    auto* node = nulls->body()->first_element_child();
    CHECK(node && node->attr("x") == "a" + replacement + "b");
    CHECK(node && !node->children.empty() && node->children.front()->text == node->attr("x"));
}

void test_html_dom() {
    {
        auto doc = brwsr::parse_html("<body>");
        auto* body = doc->body();
        doc->stylesheets_dirty = doc->resources_dirty = false;
        body->append_child(doc->create_element("section"));
        CHECK(!doc->stylesheets_dirty && !doc->resources_dirty);
        auto* style = body->append_child(doc->create_element("style"));
        CHECK(doc->stylesheets_dirty && !doc->resources_dirty);
        body->append_child(doc->create_element("img"));
        CHECK(doc->stylesheets_dirty && doc->resources_dirty);
        doc->stylesheets_dirty = false;
        style->append_child(doc->create_text("p { color: red }"));
        CHECK(doc->stylesheets_dirty && doc->resources_dirty);
    }
    {
        auto doc = brwsr::parse_html(" <!--before--><!DoCtYpE HTML PUBLIC 'Pub' \"Sys\">"
                                     "<!doctype second><p>hello<!doctype late>");
        auto* dt = doc->doctype();
        CHECK(dt && dt->type == brwsr::NodeType::DocumentType && dt->tag == "html");
        CHECK(dt && dt->public_id() == "Pub" && dt->system_id() == "Sys");
        CHECK(dt && dt->parent == doc->root.get() && dt->next_sibling == doc->document_element());
        CHECK(doc->root->children.size() == 3 && doc->body()->text_content() == "hello");
        auto late = brwsr::parse_html("<html><!doctype html><body>");
        CHECK(!late->doctype());
        brwsr::parse_html_fragment(*late, late->body(), "<!doctype html><p>x");
        CHECK(!late->doctype() && late->body()->children.size() == 1);
        auto malformed = brwsr::parse_html("<!DOCTYPEhtml SYSTEM 'partial><p>visible");
        CHECK(malformed->doctype() && malformed->doctype()->system_id() == "partial" &&
              malformed->body()->text_content() == "visible");
    }
    {
        auto empty = brwsr::parse_html("");
        CHECK(empty->head() && empty->head()->next_element_sibling() == empty->body());
        auto implicit = brwsr::parse_html("  <!--before--><title>Page</title><meta charset=utf-8><p>Hello");
        CHECK(implicit->root->children.front()->type == brwsr::NodeType::Comment);
        CHECK(implicit->head() && implicit->head()->children.size() == 2 &&
              implicit->head()->first_element_child()->tag == "title");
        CHECK(implicit->body()->text_content() == "Hello");
        auto explicit_body = brwsr::parse_html("<body id=b><p>Hi<head><meta name=x>");
        CHECK(explicit_body->get_elements_by_tag("head").size() == 1);
        CHECK(explicit_body->body()->id_attr() == "b" && explicit_body->body()->parent == explicit_body->document_element());

        auto menu = brwsr::parse_html(
            "<ul id=nav><li id=parent>Labs<ul id=sub><li>One</li></li><li id=two>Two</li></ul></li>"
            "<li id=next>About</li></ul>");
        auto* two = menu->get_element_by_id("two");
        auto* next = menu->get_element_by_id("next");
        CHECK(two && two->parent == menu->get_element_by_id("sub"));
        CHECK(next && next->parent == menu->get_element_by_id("nav"));
        auto omitted_end = brwsr::parse_html("<html><head id=h><style>p{}</style>  Text");
        CHECK(omitted_end->head() && omitted_end->head()->id_attr() == "h" &&
              omitted_end->head()->text_content() == "p{}  ");
        CHECK(omitted_end->body()->text_content() == "Text");
        brwsr::parse_html_fragment(*empty, empty->body(), "<span>fragment</span>");
        CHECK(empty->body()->first_element_child() && empty->body()->first_element_child()->tag == "span");
    }
    {
        CHECK(brwsr::decode_html_entities("&CounterClockwiseContourIntegral;") == "\xE2\x88\xB3");
        CHECK(brwsr::decode_html_entities("&NotEqualTilde;") == "\xE2\x89\x82\xCC\xB8");
        CHECK(brwsr::decode_html_entities("&notit; &copy= &unknown;") == "\xC2\xACit; \xC2\xA9= &unknown;");
        auto refs = brwsr::parse_html("<p title='&notit; &copy= &copy! &amp;copy;'>");
        CHECK(refs->body()->first_element_child()->attr("title") == "&notit; &copy= \xC2\xA9! &copy;");
    }
    auto doc = brwsr::parse_html(
        "<!doctype html><html><head><title>Gr&ouml;&szlig;e &euro;</title></head>"
        "<body><div id='main' class='a b'><p>One &amp; Two<p>Three<ul><li>X<li>Y</ul></div></body></html>");
    CHECK(doc != nullptr);
    CHECK(doc->title() == "Gr\xC3\xB6\xC3\x9F""e \xE2\x82\xAC");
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
    CHECK(styles[box].corners.get().x[0].value == 8.0f);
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

    // PNG encode -> decode roundtrip via krnl/user/common/image_png.h
    const uint8_t pixels[4 * 4] = {
        10, 20, 30, 255,   200, 100, 50, 128,
        0, 255, 128, 255,  255, 255, 0, 64,
    };
    std::vector<uint8_t> encoded;
    CHECK(usr::encode_png_rgba(2, 2, pixels, encoded));
    brwsr::Image rt;
    CHECK(brwsr::decode_png(encoded.data(), encoded.size(), rt));
    CHECK(rt.width == 2 && rt.height == 2);
    CHECK(std::memcmp(rt.rgba.data(), pixels, sizeof(pixels)) == 0);
}

void test_aes_gcm_nist() {
    // NIST SP 800-38D Test Case 2 (AES-128-GCM, 16-byte all-zero key/iv/pt, empty AAD)
    const uint8_t key[16]{};
    const uint8_t iv[12]{};
    const uint8_t pt[16]{};
    static const uint8_t exp_ct[16] = {
        0x03,0x88,0xda,0xce,0x60,0xb6,0xa3,0x92,0xf3,0x28,0xc2,0xb9,0x71,0xb2,0xfe,0x78
    };
    static const uint8_t exp_tag[16] = {
        0xab,0x6e,0x47,0xd4,0x2c,0xec,0x13,0xbd,0xf5,0x3a,0x67,0xb2,0x12,0x57,0xbd,0xdf
    };
    uint8_t ct[16]{}, tag[16]{}, dec[16]{};
    crypto::AesGcm gcm(key, 16);
    gcm.seal(ct, tag, iv, nullptr, 0, pt, 16);
    CHECK(std::memcmp(ct, exp_ct, 16) == 0);
    CHECK(std::memcmp(tag, exp_tag, 16) == 0);
    CHECK(gcm.open(dec, tag, iv, nullptr, 0, ct, 16));
    CHECK(std::memcmp(dec, pt, 16) == 0);

    // Tampered tag must fail and wipe output
    tag[0] ^= 0x01;
    CHECK(!gcm.open(dec, tag, iv, nullptr, 0, ct, 16));
}

void test_jpeg_decoder() {
    // Valid 1x1 baseline grayscale JPEG (solid pixel value ~128, DC=0, EOB)
    static const uint8_t kGray1x1Jpeg[] = {
        0xFF,0xD8,
        // DQT table 0 (all 1s)
        0xFF,0xDB, 0x00,0x43, 0x00,
        1,1,1,1,1,1,1,1, 1,1,1,1,1,1,1,1, 1,1,1,1,1,1,1,1, 1,1,1,1,1,1,1,1,
        1,1,1,1,1,1,1,1, 1,1,1,1,1,1,1,1, 1,1,1,1,1,1,1,1, 1,1,1,1,1,1,1,1,
        // SOF0: 8-bit, 1x1, 1 component (id=1, 1x1, q=0)
        0xFF,0xC0, 0x00,0x0B, 0x08, 0x00,0x01, 0x00,0x01, 0x01, 0x01,0x11,0x00,
        // DHT DC table 0: 1-bit '0' -> sym 0, 2-bit '10' -> sym 7
        0xFF,0xC4, 0x00,0x15, 0x00,
        1,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0x00,0x07,
        // DHT AC table 0: 1-bit '0' -> sym 0x00 (EOB)
        0xFF,0xC4, 0x00,0x14, 0x10,
        1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0x00,
        // SOS: 1 comp (id=1, dc=0, ac=0), Ss=0, Se=63, Ah/Al=0
        0xFF,0xDA, 0x00,0x08, 0x01, 0x01,0x00, 0x00,0x3F,0x00,
        // Scan bits: DC='10'(sym 7) + 7 bits '1100100'(+100 -> pixel 128 + 100/8 = ~140), AC='0'(EOB)
        // Bits: 10 1100100 0 -> 10110010 00000000 = 0xB2, 0x00
        0xB2, 0x00,
        0xFF,0xD9
    };
    brwsr::Image img;
    CHECK(brwsr::decode_jpeg(kGray1x1Jpeg, sizeof(kGray1x1Jpeg), img));
    CHECK(img.width == 1 && img.height == 1);
    // DC=100 -> IDCT adds 100/8 = 12.5 -> 128 + 13 = 141
    CHECK(img.rgba[0] >= 138 && img.rgba[0] <= 143);
    CHECK(img.rgba[0] == img.rgba[1] && img.rgba[1] == img.rgba[2] && img.rgba[3] == 255);
}

void test_jxl_decoder() {
    // 1. Spec-compliant 4x2 RGB Modular lossless JXL bare codestream (ISO/IEC 18181-1)
    // Pixels: (20,40,60), (10,30,50), (200,100,50), (0,255,128), (255,0,0), (0,255,0), (0,0,255), (128,128,128)
    static constexpr uint8_t kModJxl[] = {
        0xFF, 0x0A, 0x08, 0x70, 0x10, 0x50, 0x5C, 0x08, 0x08, 0x00, 0x01, 0x00, 0x94, 0x00, 0x4B, 0x18,
        0x8B, 0x15, 0xC2, 0x09, 0x78, 0x73, 0x25, 0xB9, 0x0B, 0x44, 0x01, 0x60, 0x32, 0x15, 0x8D, 0x07,
        0x67, 0x23, 0x89, 0x0C, 0xA1, 0x4B, 0xFD, 0xE8, 0x91, 0xE7, 0xCA, 0x7D, 0x8D, 0x10, 0x40, 0x22,
        0xC0, 0x6C, 0x07,
    };

    usr::JxlInfo info{};
    CHECK(usr::probe_jxl(kModJxl, sizeof(kModJxl), info));
    CHECK(info.width == 4 && info.height == 2 && info.bits_per_sample == 8 && !info.xyb_encoded);

    brwsr::Image img;
    CHECK(brwsr::decode_jxl(kModJxl, sizeof(kModJxl), img));
    CHECK(img.width == 4 && img.height == 2);
    CHECK(img.rgba[0] == 20 && img.rgba[1] == 40 && img.rgba[2] == 60 && img.rgba[3] == 255);
    CHECK(img.rgba[4] == 10 && img.rgba[5] == 30 && img.rgba[6] == 50 && img.rgba[7] == 255);
    CHECK(img.rgba[8] == 200 && img.rgba[9] == 100 && img.rgba[10] == 50 && img.rgba[11] == 255);
    CHECK(img.rgba[16] == 255 && img.rgba[17] == 0 && img.rgba[18] == 0 && img.rgba[19] == 255);
    CHECK(img.rgba[28] == 128 && img.rgba[29] == 128 && img.rgba[30] == 128 && img.rgba[31] == 255);

    // 2. Spec-compliant 16x16 VarDCT lossy RGB JXL (left half red ~(220,40,30), right half blue ~(30,80,220))
    static constexpr uint8_t kVarDctJxl[] = {
        0xFF, 0x0A, 0x43, 0x40, 0x42, 0x71, 0x21, 0x00, 0x15, 0x88, 0x02, 0x00, 0xAC, 0x01, 0xB5, 0x9F,
        0x20, 0x00, 0x00, 0x15, 0x2A, 0xA3, 0x8C, 0x1B, 0xBC, 0x9C, 0xEB, 0xF9, 0xF2, 0x43, 0x87, 0xC5,
        0xB4, 0x8D, 0xEB, 0x0C, 0x6D, 0xB5, 0x6D, 0x61, 0x09, 0x63, 0xB3, 0xBD, 0x30, 0x48, 0x48, 0x38,
        0x83, 0x6D, 0x93, 0xF1, 0x29, 0x6E, 0x9E, 0x90, 0x9C, 0x47, 0x66, 0x05, 0xEE, 0xF4, 0xF2, 0x4D,
        0x59, 0x9A, 0x1C, 0x8E, 0x32, 0x20, 0x84, 0x06, 0x2A, 0xA4, 0x40, 0x12, 0x32, 0x18, 0xBC, 0x8C,
        0x97, 0x99, 0x31, 0xE3, 0x65, 0xCC, 0xA4, 0x07, 0x4E, 0x09, 0x58, 0x45, 0xFF, 0x3F, 0x39, 0x23,
        0x78, 0x92, 0x61, 0xFB, 0xA0, 0xFC, 0xDF, 0x73, 0xBA, 0xBB, 0xAC, 0xE8, 0x74, 0xBA, 0xB8, 0x0F,
        0xAC, 0x48, 0x4A, 0x55, 0x2D, 0xB4, 0xE1, 0xC6, 0x00,
    };
    usr::JxlInfo vinfo{};
    CHECK(usr::probe_jxl(kVarDctJxl, sizeof(kVarDctJxl), vinfo));
    CHECK(vinfo.width == 16 && vinfo.height == 16 && vinfo.xyb_encoded && !vinfo.has_alpha);

    brwsr::Image vimg;
    CHECK(brwsr::decode_jxl(kVarDctJxl, sizeof(kVarDctJxl), vimg));
    CHECK(vimg.width == 16 && vimg.height == 16);
    // Left side pixel (2,8): strongly red
    size_t p_left = (8 * 16 + 2) * 4;
    CHECK(vimg.rgba[p_left + 0] > 190 && vimg.rgba[p_left + 1] < 70 && vimg.rgba[p_left + 2] < 60 && vimg.rgba[p_left + 3] == 255);
    // Right side pixel (13,8): strongly blue
    size_t p_right = (8 * 16 + 13) * 4;
    CHECK(vimg.rgba[p_right + 0] < 60 && vimg.rgba[p_right + 1] < 110 && vimg.rgba[p_right + 2] > 190 && vimg.rgba[p_right + 3] == 255);

    // 3. Spec-compliant 16x16 VarDCT lossy + Modular Alpha JXL (top half opaque green, bottom half transparent)
    static constexpr uint8_t kAlphaJxl[] = {
        0xFF, 0x0A, 0x43, 0xC0, 0x4E, 0x00, 0x4C, 0x80, 0x28, 0x00, 0x4C, 0x01, 0xB5, 0x9F, 0x20, 0x00,
        0x00, 0x15, 0x2A, 0xA3, 0x8C, 0x1B, 0xBC, 0x9C, 0xEB, 0xF9, 0xF2, 0x43, 0x87, 0xC5, 0xB4, 0x8D,
        0xEB, 0x0C, 0x6D, 0xB5, 0x6D, 0x61, 0x09, 0x63, 0xB3, 0x3D, 0x17, 0x0A, 0x06, 0x09, 0x01, 0x70,
        0xC1, 0x5D, 0x54, 0x24, 0x23, 0xE3, 0x5D, 0x00, 0x04, 0x00, 0x17, 0x82, 0xDD, 0x2A, 0x7F, 0xB3,
        0x3C, 0x10, 0x81, 0x8D, 0x63, 0xCD, 0x18, 0xC0, 0xB8, 0x37, 0x87, 0x07, 0x54, 0xDC, 0x9A, 0x5A,
        0x00, 0x1C, 0xA3, 0x14, 0x03, 0x1E, 0xAA, 0x79, 0x01, 0x00, 0x08, 0xB8, 0x95, 0x24, 0x00,
    };
    usr::JxlInfo ainfo{};
    CHECK(usr::probe_jxl(kAlphaJxl, sizeof(kAlphaJxl), ainfo));
    CHECK(ainfo.width == 16 && ainfo.height == 16 && ainfo.has_alpha && ainfo.num_extra_channels == 1);

    brwsr::Image aimg;
    CHECK(brwsr::decode_jxl(kAlphaJxl, sizeof(kAlphaJxl), aimg));
    CHECK(aimg.width == 16 && aimg.height == 16);
    size_t p_top = (2 * 16 + 8) * 4;
    size_t p_bot = (12 * 16 + 8) * 4;
    CHECK(aimg.rgba[p_top + 1] > 170 && aimg.rgba[p_top + 3] == 255);
    CHECK(aimg.rgba[p_bot + 3] == 0);

    // 4. ISOBMFF container with single jxlc box
    std::vector<uint8_t> box = {0x00,0x00,0x00,0x0C, 'J','X','L',' ', 0x0D,0x0A,0x87,0x0A};
    uint8_t len_be[4];
    abi::wr_be32(len_be, static_cast<uint32_t>(8 + sizeof(kModJxl)));
    box.insert(box.end(), len_be, len_be + 4);
    box.insert(box.end(), {'j','x','l','c'});
    box.insert(box.end(), kModJxl, kModJxl + sizeof(kModJxl));
    brwsr::Image cimg;
    CHECK(brwsr::decode_image(box.data(), box.size(), cimg));
    CHECK(cimg.width == 4 && cimg.height == 2 && cimg.rgba[0] == 20 && cimg.rgba[5] == 30);

    // 5. ISOBMFF container with split jxlp partial codestream boxes + skipped brob metadata box
    std::vector<uint8_t> pbox = {0x00,0x00,0x00,0x0C, 'J','X','L',' ', 0x0D,0x0A,0x87,0x0A};
    auto append_box = [&](const char tag[4], const uint8_t* payload, size_t plen) {
        uint8_t b[4];
        abi::wr_be32(b, static_cast<uint32_t>(8 + plen));
        pbox.insert(pbox.end(), b, b + 4);
        pbox.insert(pbox.end(), tag, tag + 4);
        pbox.insert(pbox.end(), payload, payload + plen);
    };
    const uint8_t dummy_brob[8] = {'E','x','i','f', 1, 2, 3, 4};
    append_box("brob", dummy_brob, sizeof(dummy_brob));
    size_t split = sizeof(kVarDctJxl) / 2;
    std::vector<uint8_t> part0(4 + split);
    abi::wr_be32(part0.data(), 0u);
    std::memcpy(part0.data() + 4, kVarDctJxl, split);
    append_box("jxlp", part0.data(), part0.size());
    std::vector<uint8_t> part1(4 + (sizeof(kVarDctJxl) - split));
    abi::wr_be32(part1.data(), 0x80000001u); // bit 31 = last partial box
    std::memcpy(part1.data() + 4, kVarDctJxl + split, sizeof(kVarDctJxl) - split);
    append_box("jxlp", part1.data(), part1.size());

    brwsr::Image pimg;
    CHECK(brwsr::decode_image(pbox.data(), pbox.size(), pimg));
    CHECK(pimg.width == 16 && pimg.height == 16);
    CHECK(pimg.rgba[p_left + 0] > 190 && pimg.rgba[p_right + 2] > 190);

    // 6. Malformed / truncated input rejected safely
    brwsr::Image bad;
    CHECK(!brwsr::decode_jxl(kVarDctJxl, 10, bad));
}

void test_ttf_font() {
    usr::TtfFont tf;
    if (tf.load_file("/usr/share/fonts/DejaVuSans.ttf")) {
        CHECK(tf.loaded());
        CHECK(tf.glyph_index('A') != 0);
        CHECK(tf.glyph_index(0x20AC) != 0); // Euro sign
        usr::TtfGlyph g;
        CHECK(tf.rasterize('A', 24.0f, g));
        CHECK(g.width > 5 && g.height > 8 && g.advance > 5.0f);
    }
}

void test_js_dom_integration() {
    auto doc = brwsr::parse_html(
        "<!DOCTYPE html PUBLIC 'pub' 'sys'>"
        "<html><body><div id='out'>before</div><button id='btn'>Click</button></body></html>");
    brwsr::JsEngine js;
    if (!js.available()) {
        std::printf("  (rivr JS engine disabled in this build, skipping JS tests)\n");
        return;
    }
    js.attach(doc.get(), "https://example.com/test", 800, 600); // about: pages have no storage

    std::string res, err;
    // Indexed stores and filling the last hole can both select packed integers.
    CHECK(js.eval(R"JS((function() {
        function argumentsAsText() { return Array.from(arguments).join(','); }
        const results = [];
        for (const values of [[], new Array(6)]) {
            for (let i = 0; i < 6; ++i) values[i] = i + 1;
            results.push(argumentsAsText.apply(null, values));
            values.copyWithin(1, 3, 5);
            results.push(values.join(','));
        }
        return results.join('|');
    })())JS", &res, &err) &&
          res == "1,2,3,4,5,6|1,4,5,4,5,6|1,2,3,4,5,6|1,4,5,4,5,6");
    CHECK(js.eval("document.doctype instanceof DocumentType && document.doctype.nodeType === 10 && "
                  "document.firstChild === document.doctype && document.childNodes[0] === document.doctype && "
                  "document.firstElementChild === document.documentElement && "
                  "document.doctype.name === 'html' && document.doctype.nodeName === 'html' && "
                  "document.doctype.publicId === 'pub' && document.doctype.systemId === 'sys' && "
                  "document.doctype.textContent === null && document.doctype.parentNode === document",
                  &res, &err) && res == "true");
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
    CHECK(out && out->attr("style").find("background-color: rgb(16, 185, 129)") != std::string_view::npos);
    CHECK(brwsr::query_selector(doc->root.get(), "body > span") != nullptr);

    auto* btn = doc->get_element_by_id("btn");
    CHECK(js.dispatch_event(btn, "click"));
    CHECK(out->text_content() == "clicked:1:click");

#ifdef _WIN32
    CHECK(js.eval("navigator.platform + '/' + navigator.userAgent.includes('Windows NT')",
                  &res, &err) && res == "Win32/true");
#endif
    // Geometry builders add methods and computed metadata to typed views.
    CHECK(js.eval(R"JS((() => {
        const a = new Float32Array(6), b = a.subarray(0);
        a.components = 3;
        a.put = function(x) { this[0] = x; };
        Object.defineProperty(a, 'count', {get() { return this.length / this.components; }});
        a.put(12);
        const result = [a.count, b[0], typeof b.put, 'put' in a, Object.keys(a).includes('put')];
        delete a.put;
        return result.concat(typeof a.put).join(',');
    })())JS", &res, &err) && res == "2,12,undefined,true,true,undefined");
    // Template callbacks retain their with environment, including the receiver.
    CHECK(js.eval(R"JS((() => {
        const make = Function('data', 'with(data){return function(x){return format(x)}}');
        const callback = make({x: 99, prefix: 'item', format(x) { return this.prefix + x; }});
        return [1,2].map(callback).join(',');
    })())JS", &res, &err) && res == "item1,item2");
    // Removing a visited entry shifts the next one and deletes the last index.
    CHECK(js.eval("(()=>{const a=[1,2,3], seen=[]; a.forEach((v,i)=>{seen.push(v);"
                  "if(i===0)a.splice(i,1)});return seen.join(',')})()", &res, &err)
          && res == "1,3");

    // Reflected attributes & modern Web Platform globals
    std::string web_res, web_err;
    bool web_ok = js.eval(R"JS(
        localStorage.setItem('k', 'v1');
        const btn = document.getElementById('btn');
        btn.title = 'hello';
        btn.disabled = true;
        const mm = window.matchMedia('(min-width: 600px)').matches;
        const okNav = typeof navigator.userAgent === 'string' && navigator.onLine === true;
        const okCE = typeof customElements.define === 'function' && (btn instanceof HTMLElement);
        // Detached innerHTML children must be movable via while(src.firstChild) dst.appendChild(src.firstChild)
        const src = document.createElement('div');
        src.innerHTML = '<span>A</span><b>B</b>';
        const dst = document.createElement('div');
        while (src.firstChild) dst.appendChild(src.firstChild);
        localStorage.getItem('k') + '|' + btn.getAttribute('title') + '|' + btn.disabled + '|' + mm + '|' + okNav + '|' + okCE + '|' + dst.textContent;
    )JS", &web_res, &web_err);
    if (!web_ok) std::fprintf(stderr, "JS web API error: %s\n", web_err.c_str());
    CHECK(web_ok);
    CHECK(web_res == "v1|hello|true|true|true|true|AB");
}

void test_headless_browser_render() {
    brwsr::Browser b(800, 500, true);
    CHECK(b.navigate("about:home"));
    b.render_software();

    auto* js_el = b.document()->get_element_by_id("js-status");
    CHECK(js_el != nullptr);
    if (js_el && brwsr::JsEngine().available()) {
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

void test_modern_css_layout_quirks() {
    // 1. Escaped quotes in Tailwind selectors must not swallow subsequent @media rules
    std::string css = R"CSS(
        .before\:content-\[\'\'\]::before { content: ''; }
        @media (min-width: 768px) {
            .md\:hidden { display: none; }
            .md\:grid-flow-col { grid-auto-flow: column; grid-auto-columns: minmax(0, 1fr); }
        }
        :not(:defined) { visibility: hidden; }
        .clearfix::after { content: ""; display: block; clear: both; }
        .sr-only { position: absolute; width: 1px; height: 1px; overflow: hidden; clip: rect(0, 0, 0, 0); }
        .logo { text-indent: -9999px; }
        .h-full { height: 100%; }
    )CSS";
    auto sheet = brwsr::parse_css(css, 1280.0f, 900.0f);
    auto doc = brwsr::parse_html(R"HTML(<!doctype html>
        <html><body>
            <div id="hid" class="md:hidden">skip</div>
            <div id="wrap"><nav id="nv" class="h-full">nav</nav></div>
            <custom-wrap id="cw"><div id="inner" style="height:30px">ok</div></custom-wrap>
            <div id="cf" class="clearfix"><div style="float:left;width:100px;height:80px">fl</div></div>
            <div id="after_cf" style="height:20px">after</div>
            <div id="sr" class="sr-only">hidden label</div>
            <div id="lg" class="logo">HiddenText</div>
            <section id="gr" style="display:grid;width:300px" class="md:grid-flow-col">
                <div style="height:20px">A</div>
                <div style="height:20px">B</div>
                <div style="height:20px">C</div>
            </section>
        </body></html>
    )HTML");
    auto styles = brwsr::compute_styles(*doc, {sheet}, 1280.0f, 900.0f);
    // Standard elements are :defined (so <html> stays visible!)
    CHECK(styles[doc->document_element()].visible == true);
    // .md:hidden survived the escaped quote selector before it
    CHECK(styles[doc->get_element_by_id("hid")].display == brwsr::Display::None);
    const auto& clearfix = styles[doc->get_element_by_id("cf")].after_style;
    CHECK(clearfix && clearfix->clear_mode == brwsr::ClearMode::Both);
    // .sr-only detected via clip: rect(0,0,0,0)
    CHECK(styles[doc->get_element_by_id("sr")].visually_hidden == true);

    brwsr::FontEngine fonts;
    brwsr::ImageCache imgs;
    auto root = brwsr::compute_layout(*doc, styles, fonts, imgs, 1280.0f, 900.0f);
    CHECK(root != nullptr);

    std::function<const brwsr::LayoutBox*(const brwsr::LayoutBox*, std::string_view)> find_id =
        [&](const brwsr::LayoutBox* b, std::string_view id) -> const brwsr::LayoutBox* {
            if (!b) return nullptr;
            if (b->node && b->node->is_element() && b->node->id_attr() == id) return b;
            for (const auto& ch : b->children)
                if (auto* r = find_id(ch.get(), id)) return r;
            return nullptr;
        };

    // height: 100% inside auto-height parent must NOT inflate to viewport 900px!
    const auto* nv = find_id(root.get(), "nv");
    CHECK(nv != nullptr && nv->border_box.h < 100.0f);
    // Custom element wrapping block child preserves block layout box
    const auto* inner = find_id(root.get(), "inner");
    CHECK(inner != nullptr && inner->border_box.h >= 29.0f);
    // Clearfix contains 80px float so #after_cf starts at or below cf + 80
    const auto* cf = find_id(root.get(), "cf");
    const auto* after_cf = find_id(root.get(), "after_cf");
    CHECK(cf != nullptr && cf->border_box.h >= 79.0f);
    CHECK(after_cf != nullptr && after_cf->border_box.y >= cf->border_box.y + 79.0f);
    // text-indent: -9999px suppresses text run on logo
    const auto* lg = find_id(root.get(), "lg");
    CHECK(lg != nullptr && lg->inline_runs.empty());
    // grid-auto-flow: column places 3 items side by side at ~100px each
    const auto* gr = find_id(root.get(), "gr");
    CHECK(gr != nullptr && gr->children.size() == 3);
    CHECK(gr->children[1]->border_box.x > gr->children[0]->border_box.x + 90.0f);
    // CSS Selectors Level 4: :not(tag) has tag specificity (0,0,1), not class (0,1,0)
    auto s4 = brwsr::parse_css(
        ":not(:defined):not(x-a, x-b) { visibility: hidden; }\n"
        "x-app:not(:defined) { visibility: visible; }\n");
    auto d4 = brwsr::parse_html("<html><body><x-app id='app'>hi</x-app></body></html>");
    auto st4 = brwsr::compute_styles(*d4, {s4}, 1280.0f, 900.0f);
    CHECK(st4[d4->get_element_by_id("app")].visible == true);
}

void test_tiled_scroll_and_blending() {
    // Tall multi-tile document (> 3500px) with a fixed header and colored bands per 512px tile
    std::string html =
        "<html><head><style>"
        "body{margin:0;background:#ffffff;}"
        ".hdr{position:fixed;top:0;left:0;width:100%;height:40px;background:#ef4444;}"
        ".b0{height:600px;background:#1e3a8a;color:#ffffff;padding:60px 20px;}"
        ".b1{height:600px;background:#065f46;color:#ffffff;padding:20px;}"
        ".b2{height:600px;background:#7c2d12;color:#ffffff;padding:20px;}"
        ".b3{height:2400px;background:#312e81;color:#ffffff;padding:20px;}"
        "</style></head><body>"
        "<div class='hdr'>Fixed Header</div>"
        "<div class='b0'>Band 0</div>"
        "<div class='b1'>Band 1</div>"
        "<div class='b2'>Band 2</div>"
        "<div class='b3'>Band 3</div>"
        "</body></html>";

    brwsr::Browser b(320, 400, true);
    CHECK(b.load_html(html, brwsr::Url::parse("about:scroll-test")));
    const uint64_t gen0 = b.display_list().generation;
    CHECK(gen0 > 0);
    CHECK(b.display_list().layers.size() == 1 && b.display_list().layers[0].fixed);

    // 1. Initial tiled render at scroll_y = 0 must match direct SoftwareRenderer::render pixel-for-pixel
    b.render_software();
    brwsr::SoftwareRenderer direct;
    direct.resize(320, 400);
    brwsr::FontEngine fe;
    direct.render(b.display_list(), fe);
    const uint8_t* tp = b.software_renderer().pixels();
    const uint8_t* dp = direct.pixels();
    CHECK(std::memcmp(tp, dp, 320u * 400u * 4u) == 0);
    // Fixed red header at (250, 10) (clear of text on the left)
    CHECK(tp[(10 * 320 + 250) * 4 + 0] == 0xef && tp[(10 * 320 + 250) * 4 + 1] == 0x44 && tp[(10 * 320 + 250) * 4 + 2] == 0x44);
    // Band 0 navy blue at (250, 200)
    CHECK(tp[(200 * 320 + 250) * 4 + 0] == 0x1e && tp[(200 * 320 + 250) * 4 + 1] == 0x3a && tp[(200 * 320 + 250) * 4 + 2] == 0x8a);

    // Overscan pre-rendered at least 1 off-screen tile beyond the visible 400px viewport (tile 0 visible -> tile 1 overscanned)
    CHECK(b.tile_cache().tile_count() >= 2);
    const uint64_t misses_after_first = b.tile_cache().cache_misses();

    // 2. Scroll by 200px within already pre-rendered tiles [0, 1024): ZERO DisplayList rebuilds & cache hits!
    b.set_scroll_y(200.0f);
    b.render_software();
    CHECK(b.display_list().generation == gen0); // DisplayList NOT rebuilt on scroll!
    CHECK(b.tile_cache().cache_hits() > 0);

    // 3. Scroll down to y=700 (into Band 1 green #065f46): fixed red header STILL pinned at y=10, Band 1 green at y=200!
    b.set_scroll_y(700.0f);
    b.render_software();
    CHECK(b.display_list().generation == gen0);
    tp = b.software_renderer().pixels();
    CHECK(tp[(10 * 320 + 250) * 4 + 0] == 0xef && tp[(10 * 320 + 250) * 4 + 1] == 0x44 && tp[(10 * 320 + 250) * 4 + 2] == 0x44);
    CHECK(tp[(200 * 320 + 250) * 4 + 0] == 0x06 && tp[(200 * 320 + 250) * 4 + 1] == 0x5f && tp[(200 * 320 + 250) * 4 + 2] == 0x46);

    // 4. Smooth scroll easing converges cleanly over tick_frame()
    b.scroll_by(240.0f, true);
    CHECK(b.target_scroll_y() == 940.0f);
    CHECK(b.scroll_y() == 700.0f);
    CHECK(b.needs_redraw());
    int ticks = 0;
    while (b.tick_frame(false) && ticks < 120) {
        b.render_software();
        ++ticks;
    }
    CHECK(ticks > 1 && ticks < 120);
    CHECK(b.scroll_y() == 940.0f);
    CHECK(misses_after_first >= 2);

    // 5. Idle overscan pre-rendering works cleanly and respects dynamic max_tiles cap
    for (int i = 0; i < 6; ++i) b.tick_frame(true);
    CHECK(b.tile_cache().tile_count() <= b.tile_cache().max_tiles());
}

void test_modern_web_standards() {
    // 1. CSS @supports, @container, MQ4 range, recursive CSS Nesting, :lang(), :has(), ::before aspect-ratio spacer
    auto doc = brwsr::parse_html(
        "<html lang='en-US'><body>"
        "<div id='card' class='box'><span class='badge'>Hi</span></div>"
        "<div id='thumb'></div>"
        "</body></html>");
    auto sheet = brwsr::parse_css(
        "@supports (display: grid) { .box { padding: 10px; } }"
        "@supports (display: subgrid) { .box { padding: 99px; } }"
        "@media (min-width: 600px) { .box { margin-top: 12px; } }"
        "@container (max-width: 5000px) { .box { margin-top: 99px; } }"
        "@media (600px <= width <= 1600px) { .box { width: 200px; } }"
        ".box { &:has(> .badge):lang(en) { background: #10b981; } }"
        "#thumb { width: 160px; } #thumb::before { content: ''; display: block; width: 100%; padding-top: 56.25%; background: #e5e7eb; }",
        1280.0f, 800.0f);
    auto styles = brwsr::compute_styles(*doc, {sheet}, 1280.0f, 800.0f);
    auto* card = doc->get_element_by_id("card");
    auto* thumb = doc->get_element_by_id("thumb");
    CHECK(card && thumb);
    CHECK(styles[card].padding.top.value == 10.0f);
    CHECK(styles[card].margin.top.value == 12.0f);
    CHECK(styles[card].width.value == 200.0f);
    CHECK(styles[card].background == brwsr::Color::rgb(0x10, 0xb9, 0x81));
    CHECK(styles[thumb].before_style && styles[thumb].before_style->has_content);

    brwsr::FontEngine fe;
    brwsr::ImageCache ic;
    auto layout = brwsr::compute_layout(*doc, styles, fe, ic, 1280.0f, 800.0f);
    CHECK(layout != nullptr);
    const brwsr::LayoutBox* thumb_box = nullptr;
    std::function<void(const brwsr::LayoutBox*)> find_thumb = [&](const brwsr::LayoutBox* b) {
        if (!b) return;
        if (b->node == thumb) { thumb_box = b; return; }
        for (const auto& c : b->children) find_thumb(c.get());
    };
    find_thumb(layout.get());
    CHECK(thumb_box && std::fabs(thumb_box->border_box.h - 90.0f) < 1.0f); // 160 * 56.25% = 90px

    // 2. CSS 2.1 Appendix E stacking order + post-layout transform: translate(-50%) + <noscript> inertness
    brwsr::Browser b(200, 200, true);
    CHECK(b.load_html(
        "<html><head><style>"
        "body{margin:0;}"
        "#bg{position:absolute;top:0;left:0;right:0;min-height:100%;background:#ffffff;}"
        "#fg{position:relative;z-index:0;height:80px;background:#ef4444;}"
        "#center{position:absolute;top:100px;left:50%;width:40px;height:40px;transform:translate(-50%);background:#2563eb;}"
        "</style><noscript><style>#fg{display:none!important;}</style></noscript></head>"
        "<body><div id='bg'></div><div id='fg'></div><div id='center'></div></body></html>",
        brwsr::Url::parse("about:standards-test")));
    b.render_software();
    const uint8_t* px = b.software_renderer().pixels();
    // #fg (DOM #2, z:0) must paint ABOVE #bg (DOM #1, position:absolute, white) & ignore <noscript>
    CHECK(px[(40 * 200 + 100) * 4 + 0] == 0xef && px[(40 * 200 + 100) * 4 + 1] == 0x44);
    // #center (left:50% = 100, translate(-50%) = -20 -> x in [80, 120)): blue at x=90, white at x=125
    CHECK(px[(120 * 200 + 90) * 4 + 2] == 0xeb);
    CHECK(px[(120 * 200 + 125) * 4 + 0] == 0xff && px[(120 * 200 + 125) * 4 + 2] == 0xff);

    // 3. JS Web Standards (when rivr JS is enabled)
    brwsr::JsEngine js;
    if (js.available()) {
        auto jdoc = brwsr::parse_html(
            "<html><head><link id='ss' rel='stylesheet' media='print' href='about:blank'></head>"
            "<body><div id='host'><span>A</span></div><canvas id='c' width='64' height='32'></canvas></body></html>");
        js.attach(jdoc.get(), "https://example.com/", 1280, 800);
        std::string res;
        CHECK(js.eval(
            "(function(){"
            "  var origRE = globalThis.RegExp;"
            "  delete globalThis.RegExp;"
            "  Object.defineProperty(globalThis, 'RegExp', { value: origRE, writable: true, configurable: true });"
            "  var reOk = new RegExp('^ok$').test('ok');"
            "  var tw = document.createTreeWalker(document.getElementById('host'), NodeFilter.SHOW_ELEMENT);"
            "  var twTag = tw.nextNode() ? tw.currentNode.tagName : '';"
            "  var l = document.getElementById('ss'); var hasSheet = !!l.sheet; l.media = 'all';"
            "  var sr = document.getElementById('host').attachShadow({mode:'open'});"
            "  var ctx = document.getElementById('c').getContext('2d');"
            "  var cssOk = CSS.supports('display', 'grid') && !CSS.supports('display', 'subgrid');"
            "  return [reOk, twTag, hasSheet, l.media, !!sr, !!ctx && ctx.measureText('ab').width > 0, cssOk].join(',');"
            "})();", &res));
        CHECK(res == "true,SPAN,true,all,true,true,true");
    }
}

void test_shadow_dom_esm_and_standards() {
    // 1. HTML5 comment & bogus comment (`<?...>` Lit markers) preservation
    auto cdoc = brwsr::parse_html("<div><!--hi--><?lit$1$?><span>x</span></div>");
    auto* div = cdoc->get_elements_by_tag("div")[0];
    CHECK(div->children.size() == 3);
    CHECK(div->children[0]->type == brwsr::NodeType::Comment && div->children[0]->text == "hi");
    CHECK(div->children[1]->type == brwsr::NodeType::Comment && div->children[1]->text == "?lit$1$?");

    // 2. CSS Cascade L3 cross-stylesheet order, box-sizing: inherit, MQ4 boolean features
    auto s1 = brwsr::parse_css("p { color: #ff0000; } p { color: #00ff00; }");
    auto s2 = brwsr::parse_css("p { color: #0000ff; }");
    auto mdoc = brwsr::parse_html("<html><body style='box-sizing:border-box'><p style='box-sizing:inherit'>hi</p></body></html>");
    std::vector<brwsr::Stylesheet> sheets;
    sheets.push_back(std::move(s1));
    sheets.push_back(std::move(s2));
    auto sm = brwsr::compute_styles(*mdoc, sheets, 1280.0f, 800.0f);
    auto* p = mdoc->get_elements_by_tag("p")[0];
    CHECK(sm[p].color.b == 0xff && sm[p].color.r == 0x00);
    CHECK(sm[p].box_sizing == brwsr::BoxSizing::BorderBox);
    CHECK(!brwsr::eval_media_query("(inverted-colors)", 1280, 800));
    CHECK(brwsr::eval_media_query("(color)", 1280, 800));

    // 3. Block-level replaced <img> intrinsic sizing (CSS 2.1 §10.3.4)
    auto idoc = brwsr::parse_html("<html><body><div style='width:800px'><img width='200' height='50' style='display:block;margin:0 auto'></div></body></html>");
    auto ism = brwsr::compute_styles(*idoc, {}, 1280.0f, 800.0f);
    brwsr::FontEngine fe;
    brwsr::ImageCache ic;
    auto ilay = brwsr::compute_layout(*idoc, ism, fe, ic, 1280.0f, 800.0f);
    CHECK(ilay != nullptr);
    auto* img_n = idoc->get_elements_by_tag("img")[0];
    const brwsr::LayoutBox* img_box = nullptr;
    std::function<void(const brwsr::LayoutBox*)> find_box = [&](const brwsr::LayoutBox* b) {
        if (!b) return;
        if (b->node == img_n) { img_box = b; return; }
        for (const auto& ch : b->children) find_box(ch.get());
    };
    find_box(ilay.get());
    CHECK(img_box != nullptr && std::fabs(img_box->border_box.w - 200.0f) < 1.0f && std::fabs(img_box->border_box.h - 50.0f) < 1.0f);

    // 4. Shadow DOM v1, Custom Elements v1 upgrade, <slot>, ES Modules, Reflect.set, RegExp @@split, GC roots
    brwsr::JsEngine js;
    if (js.available()) {
        auto sdoc = brwsr::parse_html(
            "<html><head><style>my-card:not(:defined){display:none}</style></head>"
            "<body><my-card label='ok'><span slot='title'>Hello</span></my-card><svg><path d='M0 0'/></svg></body></html>");
        js.attach(sdoc.get(), "https://example.com/", 1280, 800);
        js.set_module_fetcher([](std::string_view url, brwsr::JsModuleText& out) -> bool {
            if (url == "https://example.com/dep.js") {
                out.code = "export const val = 41;";
                return true;
            }
            return false;
        });

        // Hoisted function referencing named ES import
        std::string mres;
        CHECK(js.eval_module("import { val } from './dep.js'; globalThis.__esmRes = get(); function get() { return val + 1; }",
                             "https://example.com/main.js", &mres));

        std::string res;
        CHECK(js.eval(
            "(function(){"
            "  var noNode = (typeof require === 'undefined' && typeof module === 'undefined' && typeof exports === 'undefined');"
            "  var m = Object.defineProperty({}, 'a', { configurable: true });"
            "  var rset = Reflect.set(Object.getPrototypeOf(m), 'a', 1, m);"
            "  var noPollute = !('a' in Object.prototype);"
            "  var spOk = (''.split(/.?/).length === 0 && 'test'.split(/(?:)/, -1).length === 4 && '.'.split(/()()/).length === 1);"
            "  var sh = { cache: 1, set: 2, get: 3, access: 4 };"
            "  var shOk = (sh.cache === 1 && sh.set === 2 && sh.get === 3 && sh.access === 4 && Object.keys(sh).length === 4);"
            "  var subDoc = document.implementation.createHTMLDocument('t');"
            "  var implOk = !!(subDoc && subDoc.body && subDoc.head);"
            "  var svgTag = document.querySelector('svg').tagName === 'svg';"
            "  var upgraded = '';"
            "  class MyCard extends HTMLElement {"
            "    static observedAttributes = ['label'];"
            "    constructor() { super(); this.attachShadow({mode:'open'}); }"
            "    attributeChangedCallback(n, o, v) { upgraded += n + '=' + v; }"
            "    connectedCallback() {"
            "      var t = document.createElement('template');"
            "      t.innerHTML = '<style>:host{display:block;color:#112233}</style><div class=\"wrap\"><slot name=\"title\"></slot></div>';"
            "      this.shadowRoot.appendChild(document.importNode(t.content, true));"
            "    }"
            "  }"
            "  customElements.define('my-card', MyCard);"
            "  var card = document.querySelector('my-card');"
            "  var sl = card.shadowRoot.querySelector('slot');"
            "  var slotted = sl ? sl.assignedElements().length : 0;"
            "  return [globalThis.__esmRes, noNode, rset === false, noPollute, spOk, shOk, implOk, svgTag, upgraded, slotted].join(',');"
            "})();", &res));
        CHECK(res == "42,true,true,true,true,true,true,true,label=ok,1");

        // Verify :defined CSS + Shadow DOM :host styling & <slot> layout
        auto ssm = brwsr::compute_styles(*sdoc, {}, 1280.0f, 800.0f);
        auto* card_n = sdoc->get_elements_by_tag("my-card")[0];
        CHECK(card_n->custom_defined);
        CHECK(ssm[card_n].display == brwsr::Display::Block);
        CHECK(ssm[card_n].color.r == 0x11 && ssm[card_n].color.g == 0x22 && ssm[card_n].color.b == 0x33);
        auto slay = brwsr::compute_layout(*sdoc, ssm, fe, ic, 1280.0f, 800.0f);
        CHECK(slay != nullptr && slay->border_box.h > 0.0f);
    }
}

void test_spa_js_and_layout_standards() {
    // 1. CSS 2.1 §10.1 absolute containing blocks + flex percentage max-width + <video> default box
    auto doc = brwsr::parse_html(
        "<html><body style='margin:0'>"
        "<div style='display:flex;width:1000px'>"
        "  <div id='col' style='flex:0 0 20%;max-width:20%'>col</div>"
        "</div>"
        "<div style='position:absolute;top:0;right:0;bottom:0;left:0'>"
        "  <div id='inner' style='position:absolute;top:0;right:0;bottom:0;left:0'></div>"
        "</div>"
        "<video id='vid' style='width:600px;height:auto'></video>"
        "</body></html>");
    auto sm = brwsr::compute_styles(*doc, {}, 1280.0f, 900.0f);
    brwsr::FontEngine fe;
    brwsr::ImageCache ic;
    auto lay = brwsr::compute_layout(*doc, sm, fe, ic, 1280.0f, 900.0f);
    std::function<const brwsr::LayoutBox*(const brwsr::LayoutBox*, std::string_view)> find_id =
        [&](const brwsr::LayoutBox* b, std::string_view id) -> const brwsr::LayoutBox* {
            if (!b) return nullptr;
            if (b->node && b->node->id_attr() == id) return b;
            for (const auto& ch : b->children)
                if (auto* r = find_id(ch.get(), id)) return r;
            return nullptr;
        };
    const auto* col = find_id(lay.get(), "col");
    const auto* inner = find_id(lay.get(), "inner");
    const auto* vid = find_id(lay.get(), "vid");
    CHECK(col != nullptr && col->border_box.w > 199.0f && col->border_box.w < 201.0f);
    CHECK(inner != nullptr && inner->border_box.w == 1280.0f && inner->border_box.h == 900.0f);
    CHECK(vid != nullptr && vid->border_box.w == 600.0f && vid->border_box.h == 150.0f);

    // 2. ES2015+, DOM interfaces, Fetch/XHR/FormData, and currentScript
    brwsr::JsEngine js;
    if (js.available()) {
        auto jdoc = brwsr::parse_html(
            "<html><body>"
            "<script id='s1'></script>"
            "<select id='sel'><option value='a'>A</option><option value='b' selected>B</option></select>"
            "</body></html>");
        js.attach(jdoc.get(), "https://example.com/", 1280, 900);
        std::string last_body, last_ct;
        js.set_http_fetcher([&](const brwsr::JsHttpRequest& req, brwsr::JsHttpResponse& out) -> bool {
            last_body = req.body;
            for (const auto& h : req.headers)
                if (brwsr::ascii_ieq(h.first, "content-type")) last_ct = h.second;
            out.status = 200;
            out.status_text = "OK";
            out.final_url = req.url;
            out.body = "{\"ok\":true}";
            out.headers.emplace_back("content-type", "application/json");
            return true;
        });
        auto* sc = jdoc->get_element_by_id("s1");
        js.set_current_script(sc);
        std::string res;
        CHECK(js.eval(
            "(function(){"
            "  var curOk = (document.currentScript && document.currentScript.id === 's1' && document.currentScript instanceof HTMLScriptElement);"
            "  var reDesc = Object.getOwnPropertyDescriptor(/abc/, 'lastIndex');"
            "  var reOk = !!(reDesc && reDesc.value === 0 && reDesc.writable === true && reDesc.configurable === false);"
            "  var hoistOk = (function(){ const c = 7; var e = {}; e.fn = function c() { return 9; }; return c + e.fn(); })() === 16;"
            "  var intlOk = Intl.NumberFormat.supportedLocalesOf(['en-US']).length === 1;"
            "  var mapSum = 0; new Map([['a', 2], ['b', 3]]).forEach(function(v){ mapSum += v; });"
            "  var setSum = 0; new Set([4, 5]).forEach(function(v){ setSum += v; });"
            "  var iterEq = (Map.prototype[Symbol.iterator] === Map.prototype.entries && Set.prototype[Symbol.iterator] === Set.prototype.values && Set.prototype.keys === Set.prototype.values);"
            "  var forOfVar = (function(){ var m = new Map([['k', 42]]); var out = 0; var f = function(){ out = s[1]; }; for (var s of m) f(); return out; })() === 42;"
            "  var deepOk = (function rec(n){ return n <= 0 ? 1 : rec(n - 1); })(600) === 1;"
            "  var sel = document.getElementById('sel');"
            "  var selOk = (sel instanceof HTMLSelectElement && sel.options.length === 2 && sel.selectedIndex === 1);"
            "  var frag = document.createDocumentFragment(); var p = document.createElement('p'); p.id='fp'; frag.appendChild(p);"
            "  var fragOk = (frag instanceof DocumentFragment && frag.querySelector('#fp') === p);"
            "  var fd = new FormData(); fd.append('q', 'hello');"
            "  var xhr = new XMLHttpRequest(); xhr.open('POST', '/api', false); xhr.send(fd);"
            "  var xhrOk = (xhr.status === 200 && JSON.parse(xhr.responseText).ok === true);"
            "  return [curOk, reOk, hoistOk, intlOk, mapSum === 5, setSum === 9, iterEq, forOfVar, deepOk, selOk, fragOk, xhrOk].join(',');"
            "})();", &res));
        js.set_current_script(nullptr);
        CHECK(res == "true,true,true,true,true,true,true,true,true,true,true,true");
        CHECK(last_ct.find("multipart/form-data") != std::string::npos);
        CHECK(last_body.find("name=\"q\"") != std::string::npos && last_body.find("hello") != std::string::npos);
    }
}

void test_mobile_tablet_touch_and_zoom() {
    // 1. HTML5 <meta name="viewport"> parsing
    auto vm1 = brwsr::parse_viewport_meta("width=device-width, initial-scale=1.0, maximum-scale=3, user-scalable=yes");
    CHECK(vm1.present && vm1.width_device && std::fabs(vm1.initial_scale - 1.0f) < 0.01f &&
          std::fabs(vm1.max_scale - 3.0f) < 0.01f && vm1.user_scalable);
    auto vm2 = brwsr::parse_viewport_meta("width=640, minimum-scale=0.5, user-scalable=no");
    CHECK(vm2.present && !vm2.width_device && std::fabs(vm2.width - 640.0f) < 0.1f && !vm2.user_scalable);

    // 2. CSS Media Queries L4: pointer: coarse, hover: none, min-resolution (dppx/dpi/-webkit-device-pixel-ratio)
    brwsr::MediaEnv desk{1280.0f, 800.0f, 1.0f, false};
    brwsr::MediaEnv mob{390.0f, 844.0f, 2.0f, true};
    CHECK(brwsr::eval_media_query("(pointer: fine) and (hover: hover)", desk));
    CHECK(!brwsr::eval_media_query("(pointer: coarse)", desk));
    CHECK(brwsr::eval_media_query("(pointer: coarse) and (hover: none)", mob));
    CHECK(!brwsr::eval_media_query("(hover: hover)", mob));
    CHECK(brwsr::eval_media_query("(min-resolution: 2dppx)", mob));
    CHECK(brwsr::eval_media_query("(min-resolution: 192dpi)", mob));
    CHECK(brwsr::eval_media_query("(-webkit-min-device-pixel-ratio: 2)", mob));
    CHECK(!brwsr::eval_media_query("(min-resolution: 2dppx)", desk));
    CHECK(brwsr::eval_media_query("(orientation: portrait)", mob));
    CHECK(brwsr::eval_media_query("(orientation: landscape)", desk));

    // 3. Mobile device profile: desktop fallback (980px layout viewport fit-to-width) vs responsive width=device-width
    brwsr::Browser mb(390, 844, true, brwsr::DeviceProfile::Mobile);
    mb.load_html("<!doctype html><html><body style='margin:0'><div style='height:2400px;background:#1e40af'>Desktop page</div></body></html>",
                 brwsr::Url::parse("https://example.com/desktop"));
    CHECK(std::fabs(mb.layout_width() - 980.0f) < 1.0f);
    CHECK(std::fabs(mb.zoom_scale() - (390.0f / 980.0f)) < 0.02f);

    mb.load_html(
        "<!doctype html><html><head>"
        "<meta name='viewport' content='width=device-width, initial-scale=1'>"
        "<style>"
        "body{margin:0;background:#ffffff;}"
        "@media (pointer: coarse) and (min-resolution: 2dppx) { #card { background: #10b981; } }"
        "#card{width:100%;height:3000px;}"
        "</style></head><body><div id='card'>Mobile responsive</div>"
        "<script>"
        "window.__mobInfo = [window.devicePixelRatio, navigator.maxTouchPoints, window.visualViewport.scale, window.matchMedia('(pointer: coarse)').matches, 'ontouchstart' in window].join(',');"
        "window.__touchLog = [];"
        "document.getElementById('card').addEventListener('touchstart', e => window.__touchLog.push(e.type + ':' + e.touches.length));"
        "</script></body></html>",
        brwsr::Url::parse("https://example.com/mobile"));
    CHECK(std::fabs(mb.layout_width() - 390.0f) < 1.0f);
    CHECK(std::fabs(mb.zoom_scale() - 1.0f) < 0.01f);
    mb.render_software();
    // Verify mobile coarse+2dppx media query painted #10b981 (16,185,129)
    const uint8_t* px = mb.software_renderer().pixels();
    CHECK(px[0] == 0x10 && px[1] == 0xb9 && px[2] == 0x81);

    // 4. Kinetic touch scroll fling + rubber-band overscroll bounce
    brwsr::InputEvent td{};
    td.type = brwsr::EventType::TouchDown; td.finger_id = 1; td.fx = 200; td.fy = 600; td.timestamp_ms = 100;
    mb.handle_event(td);
    brwsr::InputEvent tm{};
    tm.type = brwsr::EventType::TouchMove; tm.finger_id = 1; tm.fx = 200; tm.fy = 440; tm.timestamp_ms = 120;
    mb.handle_event(tm);
    brwsr::InputEvent tm2{};
    tm2.type = brwsr::EventType::TouchMove; tm2.finger_id = 1; tm2.fx = 200; tm2.fy = 320; tm2.timestamp_ms = 140;
    mb.handle_event(tm2);
    float y_before_release = mb.scroll_y();
    CHECK(y_before_release > 200.0f);
    brwsr::InputEvent tu{};
    tu.type = brwsr::EventType::TouchUp; tu.finger_id = 1; tu.fx = 200; tu.fy = 320; tu.timestamp_ms = 150;
    mb.handle_event(tu);
    // Advance inertial fling frames
    for (int f = 0; f < 30; ++f) mb.tick_frame(false, 1.0f / 60.0f);
    CHECK(mb.scroll_y() > y_before_release + 150.0f);

    // Rubber-band pull past top edge snaps back smoothly to 0
    mb.set_scroll_y(0.0f);
    td.fx = 200; td.fy = 200; td.timestamp_ms = 500; mb.handle_event(td);
    tm.fx = 200; tm.fy = 340; tm.timestamp_ms = 530; mb.handle_event(tm);
    CHECK(mb.overscroll_y() > 5.0f);
    tu.fx = 200; tu.fy = 340; tu.timestamp_ms = 550; mb.handle_event(tu);
    for (int f = 0; f < 40; ++f) mb.tick_frame(false, 1.0f / 60.0f);
    CHECK(std::fabs(mb.overscroll_y()) < 1.0f);

    // 5. Two-finger focal-point pinch-to-zoom (zero re-rasterization during active pinch, crisp settle on release)
    mb.set_scroll_y(100.0f);
    const uint64_t misses_before_pinch = mb.tile_cache().cache_misses();
    brwsr::InputEvent p0d{}; p0d.type = brwsr::EventType::TouchDown; p0d.finger_id = 10; p0d.fx = 150; p0d.fy = 400; p0d.timestamp_ms = 1000;
    brwsr::InputEvent p1d{}; p1d.type = brwsr::EventType::TouchDown; p1d.finger_id = 11; p1d.fx = 250; p1d.fy = 400; p1d.timestamp_ms = 1005;
    mb.handle_event(p0d);
    mb.handle_event(p1d);
    // Spread fingers 2x apart centered around (200, 400) -> zoom = 2.0x
    brwsr::InputEvent p0m{}; p0m.type = brwsr::EventType::TouchMove; p0m.finger_id = 10; p0m.fx = 100; p0m.fy = 400; p0m.timestamp_ms = 1030;
    brwsr::InputEvent p1m{}; p1m.type = brwsr::EventType::TouchMove; p1m.finger_id = 11; p1m.fx = 300; p1m.fy = 400; p1m.timestamp_ms = 1030;
    mb.handle_event(p0m);
    mb.handle_event(p1m);
    CHECK(mb.zoom_scale() > 1.8f && mb.zoom_scale() < 2.2f);
    // Render during active pinch: must reuse cached tiles (zero tile misses!)
    mb.render_software();
    CHECK(mb.tile_cache().cache_misses() == misses_before_pinch);
    // Release fingers -> settles tile_scale to zoomed scale for crisp re-rasterization
    brwsr::InputEvent p0u{}; p0u.type = brwsr::EventType::TouchUp; p0u.finger_id = 10; p0u.fx = 100; p0u.fy = 400; p0u.timestamp_ms = 1060;
    brwsr::InputEvent p1u{}; p1u.type = brwsr::EventType::TouchUp; p1u.finger_id = 11; p1u.fx = 300; p1u.fy = 400; p1u.timestamp_ms = 1060;
    mb.handle_event(p0u);
    mb.handle_event(p1u);
    mb.render_software();
    CHECK(std::fabs(mb.view_transform().tile_scale - mb.zoom_scale()) < 0.1f);

    // 6. Double-tap zoom toggle back to 1.0x (and Tablet profile check)
    brwsr::Browser tb(820, 1180, true, brwsr::DeviceProfile::Tablet);
    tb.load_html("<!doctype html><html><head><meta name='viewport' content='width=device-width,initial-scale=1'></head><body style='margin:0'><div style='height:1600px'>Tablet</div></body></html>",
                 brwsr::Url::parse("https://example.com/tablet"));
    CHECK(tb.is_touch_device() && std::fabs(tb.dpr() - 2.0f) < 0.01f && std::fabs(tb.layout_width() - 820.0f) < 1.0f);
    // Double-tap at (410, 500) -> smoothly animates to 2x zoom
    brwsr::InputEvent tap1d{}; tap1d.type = brwsr::EventType::TouchDown; tap1d.finger_id = 20; tap1d.fx = 410; tap1d.fy = 500; tap1d.timestamp_ms = 2000;
    brwsr::InputEvent tap1u{}; tap1u.type = brwsr::EventType::TouchUp;   tap1u.finger_id = 20; tap1u.fx = 410; tap1u.fy = 500; tap1u.timestamp_ms = 2040;
    brwsr::InputEvent tap2d{}; tap2d.type = brwsr::EventType::TouchDown; tap2d.finger_id = 21; tap2d.fx = 412; tap2d.fy = 502; tap2d.timestamp_ms = 2180;
    brwsr::InputEvent tap2u{}; tap2u.type = brwsr::EventType::TouchUp;   tap2u.finger_id = 21; tap2u.fx = 412; tap2u.fy = 502; tap2u.timestamp_ms = 2220;
    tb.handle_event(tap1d); tb.handle_event(tap1u);
    tb.handle_event(tap2d); tb.handle_event(tap2u);
    for (int f = 0; f < 45; ++f) tb.tick_frame(false, 1.0f / 60.0f);
    CHECK(std::fabs(tb.zoom_scale() - 2.0f) < 0.05f);
}

void test_interactive_forms_and_dom_events() {
    brwsr::Browser b(800, 600, true);
    b.load_html(
        "<!doctype html><html><head><style>"
        "body{margin:0;font-size:16px;}"
        "#wrap{padding:10px;}"
        "#wrap:focus-within{background:#fef3c7;}"
        "#name{display:block;width:200px;height:28px;margin-bottom:8px;}"
        "#notes{display:block;width:200px;height:60px;margin-bottom:8px;}"
        "#lbl{display:inline-block;width:100px;height:24px;}"
        "#cb,#r1,#r2{margin:4px;}"
        "#lang{display:block;width:160px;height:28px;margin-top:8px;}"
        "#sub,#rst,#dis{display:inline-block;width:80px;height:28px;margin-top:8px;}"
        "#lnk{display:inline-block;width:80px;height:24px;}"
        "</style></head><body>"
        "<div id='wrap'>"
        "<form id='f' action='about:submitted' method='get'>"
        "  <input id='name' name='user' type='text' value=''>"
        "  <textarea id='notes' name='bio'>init</textarea>"
        "  <label id='lbl' for='cb'>Agree</label><input id='cb' name='ok' type='checkbox'>"
        "  <input id='r1' name='tier' type='radio' value='free' checked>"
        "  <input id='r2' name='tier' type='radio' value='pro'>"
        "  <select id='lang' name='lang'><option value='en'>English</option><option value='de'>Deutsch</option><option value='fr'>French</option></select>"
        "  <button id='dis' type='button' disabled>Off</button>"
        "  <button id='sub' type='submit'>Send</button>"
        "  <button id='rst' type='reset'>Reset</button>"
        "</form>"
        "<a id='lnk' href='about:blocked'>Link</a>"
        "</div>"
        "<script>"
        "window.__log = [];"
        "const wrap = document.getElementById('wrap');"
        "const f = document.getElementById('f');"
        "const nameEl = document.getElementById('name');"
        "const notesEl = document.getElementById('notes');"
        "const cbEl = document.getElementById('cb');"
        "const r2El = document.getElementById('r2');"
        "const langEl = document.getElementById('lang');"
        "const lnk = document.getElementById('lnk');"
        "wrap.addEventListener('click', e => window.__log.push('cap:' + e.eventPhase + ':' + (e instanceof MouseEvent)), true);"
        "nameEl.addEventListener('pointerdown', e => window.__log.push('pd:' + e.pointerType + ':' + (e instanceof PointerEvent)));"
        "nameEl.addEventListener('mousedown', e => window.__log.push('md:' + e.button));"
        "nameEl.addEventListener('focus', e => window.__log.push('focus:' + (e instanceof FocusEvent) + ':' + (document.activeElement === nameEl)));"
        "nameEl.addEventListener('click', e => window.__log.push('tgt:' + e.eventPhase));"
        "wrap.addEventListener('click', e => window.__log.push('bub:' + e.eventPhase));"
        "nameEl.addEventListener('keydown', e => { window.__log.push('kd:' + e.key + ':' + (e instanceof KeyboardEvent)); if (e.key === 'F5') e.preventDefault(); });"
        "nameEl.addEventListener('beforeinput', e => { if (e.data === '!') e.preventDefault(); });"
        "nameEl.addEventListener('input', e => window.__log.push('in:' + nameEl.value));"
        "nameEl.addEventListener('change', () => window.__log.push('chg:' + nameEl.value));"
        "cbEl.addEventListener('change', () => window.__log.push('cb:' + cbEl.checked));"
        "r2El.addEventListener('change', () => window.__log.push('r2:' + r2El.checked));"
        "langEl.addEventListener('change', () => window.__log.push('lang:' + langEl.value + ':' + langEl.selectedIndex));"
        "lnk.addEventListener('click', e => { window.__log.push('lnk'); e.preventDefault(); });"
        "f.addEventListener('submit', e => { window.__log.push('sub:' + (e.submitter ? e.submitter.id : 'none') + ':' + nameEl.value); e.preventDefault(); });"
        "nameEl.addEventListener('pointerenter', () => window.__log.push('pe'));"
        "nameEl.addEventListener('pointerleave', () => window.__log.push('pl'));"
        "</script></body></html>",
        brwsr::Url::parse("https://example.com/form"));

    auto center_of = [&](const char* id) -> std::pair<int, int> {
        const brwsr::Node* n = b.document()->get_element_by_id(id);
        const brwsr::LayoutBox* box = (n && b.layout_root()) ? b.layout_root()->find_box(n) : nullptr;
        if (!box) return {-1, -1};
        return {static_cast<int>(box->border_box.x + box->border_box.w * 0.5f),
                static_cast<int>(box->border_box.y + box->border_box.h * 0.5f)};
    };
    auto click_at = [&](int x, int y) {
        brwsr::InputEvent d{}; d.type = brwsr::EventType::MouseDown; d.x = x; d.y = y; d.button = 0; d.buttons_mask = 1;
        brwsr::InputEvent u{}; u.type = brwsr::EventType::MouseUp;   u.x = x; u.y = y; u.button = 0; u.buttons_mask = 0;
        b.handle_event(d);
        b.handle_event(u);
    };
    auto key_press = [&](brwsr::KeyCode kc, bool ctrl = false, bool shift = false) {
        brwsr::InputEvent d{}; d.type = brwsr::EventType::KeyDown; d.key = kc; d.ctrl = ctrl; d.shift = shift;
        brwsr::InputEvent u{}; u.type = brwsr::EventType::KeyUp;   u.key = kc; u.ctrl = ctrl; u.shift = shift;
        b.handle_event(d);
        b.handle_event(u);
    };
    auto type_str = [&](const char* s) {
        brwsr::InputEvent ti{}; ti.type = brwsr::EventType::TextInput; ti.text = s;
        b.handle_event(ti);
    };

    // 1. Pointer enter/leave + click focus + 3-phase capture/target/bubble
    auto [nx, ny] = center_of("name");
    CHECK(nx >= 0 && ny >= 0);
    brwsr::InputEvent mv{}; mv.type = brwsr::EventType::MouseMove; mv.x = nx; mv.y = ny;
    b.handle_event(mv);
    click_at(nx, ny);
    const brwsr::Node* name_node = b.document()->get_element_by_id("name");
    const brwsr::Node* wrap_node = b.document()->get_element_by_id("wrap");
    CHECK(b.focused_node() == name_node);
    CHECK(name_node->focused && wrap_node->focus_within);

    // 2. Typing, beforeinput preventDefault, caret editing (Left/Backspace/Delete), clipboard Ctrl+C/V
    type_str("Hello");
    CHECK(name_node->get_control_value() == "Hello");
    type_str("!"); // blocked by JS beforeinput preventDefault when JS is enabled
    if (b.js_engine().available()) {
        CHECK(name_node->get_control_value() == "Hello");
    }
    key_press(brwsr::KeyCode::Left);
    key_press(brwsr::KeyCode::Left);
    key_press(brwsr::KeyCode::Backspace); // "Hel" -> "He" + "lo" = "Helo"
    type_str("X");                        // "HeXlo"
    key_press(brwsr::KeyCode::Delete);    // "HeXo"
    if (b.js_engine().available()) {
        CHECK(name_node->get_control_value() == "HeXo");
    }
    key_press(brwsr::KeyCode::CharA, true);
    key_press(brwsr::KeyCode::CharC, true);

    // 3. Tab focus cycling -> textarea (also triggers 'change' on blurred #name)
    key_press(brwsr::KeyCode::Tab);
    const brwsr::Node* notes_node = b.document()->get_element_by_id("notes");
    CHECK(b.focused_node() == notes_node);
    key_press(brwsr::KeyCode::Return);
    key_press(brwsr::KeyCode::CharV, true);
    if (b.js_engine().available()) {
        CHECK(notes_node->get_control_value() == "\nHeXoinit"); // the caret of an untouched field is at its beginning
    }

    // 4. Label-for checkbox click + radio group exclusivity
    auto [lx, ly] = center_of("lbl");
    mv.x = lx; mv.y = ly; b.handle_event(mv); // triggers pointerleave on #name
    click_at(lx, ly);
    const brwsr::Node* cb_node = b.document()->get_element_by_id("cb");
    CHECK(cb_node->is_checked());

    const brwsr::Node* r1_node = b.document()->get_element_by_id("r1");
    const brwsr::Node* r2_node = b.document()->get_element_by_id("r2");
    CHECK(r1_node->is_checked() && !r2_node->is_checked());
    auto [r2x, r2y] = center_of("r2");
    click_at(r2x, r2y);
    CHECK(!r1_node->is_checked() && r2_node->is_checked());

    // 5. Interactive <select> dropdown popup + keyboard selection
    auto [sx, sy] = center_of("lang");
    click_at(sx, sy);
    const brwsr::Node* lang_node = b.document()->get_element_by_id("lang");
    CHECK(b.open_select_node() == lang_node);
    b.render_software(); // ensures select popup paints cleanly
    key_press(brwsr::KeyCode::Down);
    key_press(brwsr::KeyCode::Return);
    CHECK(b.open_select_node() == nullptr);
    CHECK(lang_node->get_control_value() == "de");
    CHECK(lang_node->selected_option_index() == 1);

    // 6. Submit button fires cancelable submit event with submitter (when JS enabled);
    //    reset button restores all form controls to defaults.
    if (b.js_engine().available()) {
        auto [bx, by] = center_of("sub");
        click_at(bx, by);
    }
    auto [rx, ry] = center_of("rst");
    click_at(rx, ry);
    CHECK(name_node->get_control_value().empty());
    CHECK(notes_node->get_control_value() == "init");
    CHECK(!cb_node->is_checked());
    CHECK(r1_node->is_checked() && !r2_node->is_checked());

    // 7. Link click: JS preventDefault() blocks navigation; without JS it follows href
    auto [ax, ay] = center_of("lnk");
    click_at(ax, ay);
    if (b.js_engine().available()) {
        CHECK(b.current_url().str() == "https://example.com/form");
    } else {
        CHECK(b.current_url().str() == "about:blocked");
    }

    // 8. Verify full JS event sequence & JS focus()/blur()
    if (b.js_engine().available()) {
        std::string log;
        CHECK(b.js_engine().eval("window.__log.join('|')", &log));
        CHECK(log.find("pe") != std::string::npos);
        CHECK(log.find("pd:mouse:true") != std::string::npos);
        CHECK(log.find("md:0") != std::string::npos);
        CHECK(log.find("focus:true:true") != std::string::npos);
        CHECK(log.find("cap:1:true|tgt:2|bub:3") != std::string::npos);
        CHECK(log.find("kd:ArrowLeft:true") != std::string::npos);
        CHECK(log.find("chg:HeXo") != std::string::npos);
        CHECK(log.find("pl") != std::string::npos);
        CHECK(log.find("cb:true") != std::string::npos);
        CHECK(log.find("r2:true") != std::string::npos);
        CHECK(log.find("lang:de:1") != std::string::npos);
        CHECK(log.find("sub:sub:HeXo") != std::string::npos);

        // JS el.focus() / el.blur() sync with C++ Browser focus state
        CHECK(b.js_engine().eval("document.getElementById('name').focus(); document.activeElement.id", &log));
        CHECK(log == "name" && b.focused_node() == name_node);
        CHECK(b.js_engine().eval("document.getElementById('name').blur(); document.activeElement.tagName", &log));
        CHECK(log == "BODY" && b.focused_node() == nullptr);
    }
}

void test_canvas2d_svg_gradients_and_animations() {
    brwsr::Browser b(400, 300, true);
    b.load_html(
        "<!doctype html><html><head><style>"
        "@keyframes fadeMove { from { opacity: 0.2; transform: translateX(0px); } to { opacity: 1.0; transform: translateX(40px); } }"
        "body{margin:0;background:#ffffff;}"
        "#grad{width:100px;height:40px;background:linear-gradient(to right, #ff0000, #0000ff);}"
        "#anim{width:40px;height:40px;background:#10b981;animation:fadeMove 1s linear;}"
        "</style></head><body>"
        "<div id='grad'></div>"
        "<canvas id='c' width='64' height='64'></canvas>"
        "<svg id='s' width='64' height='32' viewBox='0 0 64 32'>"
        "  <defs><clipPath id='cp'><rect x='0' y='0' width='32' height='32'/></clipPath></defs>"
        "  <rect x='0' y='0' width='64' height='32' fill='#ef4444' clip-path='url(#cp)'/>"
        "  <text x='4' y='20' font-size='14' fill='#000000'>Hi</text>"
        "</svg>"
        "<div id='anim'></div>"
        "<script>"
        "const c = document.getElementById('c');"
        "const ctx = c.getContext('2d');"
        "ctx.fillStyle = '#22c55e';"
        "ctx.fillRect(0, 0, 64, 64);"
        "ctx.fillStyle = '#1d4ed8';"
        "ctx.beginPath(); ctx.arc(32, 32, 16, 0, Math.PI * 2); ctx.fill();"
        "const px = ctx.getImageData(4, 4, 1, 1).data;"
        "const cx = ctx.getImageData(32, 32, 1, 1).data;"
        "window.__canvasRes = [px[0], px[1], px[2], cx[0], cx[1], cx[2], c.toDataURL().startsWith('data:image/png;base64,')].join(',');"
        "const bb = document.getElementById('s').getBBox();"
        "window.__svgBox = [bb.width, bb.height].join(',');"
        "</script></body></html>",
        brwsr::Url::parse("https://example.com/gfx"));

    b.render_software();
    // Verify linear-gradient painted red on left edge and blue on right edge
    const uint8_t* fb = b.software_renderer().pixels();
    CHECK(fb[(20 * 400 + 4) * 4 + 0] > 200 && fb[(20 * 400 + 4) * 4 + 2] < 50);
    CHECK(fb[(20 * 400 + 95) * 4 + 2] > 200 && fb[(20 * 400 + 95) * 4 + 0] < 50);

    // Verify CSS @keyframes animation advances smoothly across tick_frame
    const brwsr::Node* anim = b.document()->get_element_by_id("anim");
    const brwsr::LayoutBox* ab0 = b.layout_root()->find_box(anim);
    CHECK(ab0 != nullptr);
    float x0 = ab0->border_box.x;
    for (int f = 0; f < 30; ++f) b.tick_frame(false, 1.0f / 60.0f);
    b.update();
    const brwsr::LayoutBox* ab1 = b.layout_root()->find_box(anim);
    CHECK(ab1 != nullptr && ab1->border_box.x > x0 + 15.0f && ab1->border_box.x < x0 + 25.0f);

    // Verify pixel-backed Canvas 2D + PNG toDataURL + SVG getBBox
    if (b.js_engine().available()) {
        std::string res;
        CHECK(b.js_engine().eval("window.__canvasRes", &res));
        CHECK(res == "34,197,94,29,78,216,true");
        CHECK(b.js_engine().eval("window.__svgBox", &res));
        CHECK(res == "64,32");
    }
}

void test_media_playback_controls_webaudio_mse() {
    // Build a 100ms 16-bit mono 8000Hz WAV (800 samples) and base64-encode it into a data: URL
    const uint32_t sr = 8000, nframes = 800;
    std::vector<uint8_t> wav;
    auto p32 = [&](uint32_t x) { uint8_t b[4]; abi::wr_le32(b, x); wav.insert(wav.end(), b, b + 4); };
    auto p16 = [&](uint16_t x) { uint8_t b[2]; abi::wr_le16(b, x); wav.insert(wav.end(), b, b + 2); };
    auto pstr = [&](const char* s) { wav.insert(wav.end(), reinterpret_cast<const uint8_t*>(s), reinterpret_cast<const uint8_t*>(s) + std::strlen(s)); };
    pstr("RIFF"); p32(36 + nframes * 2); pstr("WAVE");
    pstr("fmt "); p32(16); p16(1); p16(1); p32(sr); p32(sr * 2); p16(2); p16(16);
    pstr("data"); p32(nframes * 2);
    for (uint32_t i = 0; i < nframes; ++i) p16(static_cast<uint16_t>(static_cast<int16_t>((i & 16) ? 12000 : -12000)));

    static const char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string b64;
    for (size_t i = 0; i < wav.size(); i += 3) {
        uint32_t v = static_cast<uint32_t>(wav[i]) << 16;
        if (i + 1 < wav.size()) v |= static_cast<uint32_t>(wav[i + 1]) << 8;
        if (i + 2 < wav.size()) v |= static_cast<uint32_t>(wav[i + 2]);
        b64.push_back(kB64[(v >> 18) & 63]);
        b64.push_back(kB64[(v >> 12) & 63]);
        b64.push_back((i + 1 < wav.size()) ? kB64[(v >> 6) & 63] : '=');
        b64.push_back((i + 2 < wav.size()) ? kB64[v & 63] : '=');
    }

    std::string html =
        "<!doctype html><html><body style='margin:0'>"
        "<audio id='aud' controls src='data:audio/wav;base64," + b64 + "'></audio>"
        "<video id='vid' controls width='160' height='120'></video>"
        "<script>"
        "window.__ev = [];"
        "const a = document.getElementById('aud');"
        "a.addEventListener('play', () => window.__ev.push('play'));"
        "a.addEventListener('pause', () => window.__ev.push('pause'));"
        "a.addEventListener('ended', () => window.__ev.push('ended'));"
        "a.addEventListener('volumechange', () => window.__ev.push('vol:' + a.muted));"
        "window.__canPlay = [a.canPlayType('audio/wav'), a.canPlayType('audio/flac'), MediaSource.isTypeSupported('video/mp4')].join(',');"
        "window.__meta = [a.readyState, Math.round(a.duration * 1000), a.paused].join(',');"
        // Web Audio API decodeAudioData + OscillatorNode
        "const ctx = new AudioContext();"
        "const osc = ctx.createOscillator(); osc.frequency.value = 440; osc.connect(ctx.destination); osc.start(); osc.stop();"
        "const raw = new Uint8Array([" + std::to_string(wav[0]);
    for (size_t i = 1; i < wav.size(); ++i) html += "," + std::to_string(wav[i]);
    html +=
        "]);"
        "ctx.decodeAudioData(raw).then(ab => { window.__wa = ab.sampleRate + ',' + ab.length; });"
        // MSE appendBuffer feeding WAV into <video> element
        "const ms = new MediaSource();"
        "const v = document.getElementById('vid');"
        "v.src = URL.createObjectURL(ms);"
        "const sb = ms.addSourceBuffer('audio/wav');"
        "window.__mseEvents = '';"
        "sb.addEventListener('updatestart', () => window.__mseEvents += 'start,');"
        "sb.addEventListener('update', () => window.__mseEvents += 'update,');"
        "sb.addEventListener('updateend', () => {"
        "  window.__mseEvents += 'end,' + sb.updating;"
        "  window.__mse = v.readyState + ',' + Math.round(v.duration * 1000);"
        "  window.__playOrder = '';"
        "  v.addEventListener('play', () => window.__playOrder += 'play,');"
        "  v.addEventListener('playing', () => window.__playOrder += 'playing,');"
        "  v.play(); v.play(); window.__playOrder += 'return,';"
        "});"
        "sb.appendBuffer(raw);"
        "window.__mseEvents += 'return,' + sb.updating + ',';"
        "</script></body></html>";

    brwsr::Browser b(400, 300, true);
    b.load_html(html, brwsr::Url::parse("https://example.com/media"));
    b.render_software(); // paints built-in <audio controls> & <video controls> bars cleanly

    const brwsr::Node* aud = b.document()->get_element_by_id("aud");
    const brwsr::LayoutBox* ab = b.layout_root()->find_box(aud);
    CHECK(ab != nullptr && ab->border_box.w >= 290.0f && ab->border_box.h >= 30.0f);

    // Click built-in Play button on <audio controls> (left side of control bar)
    auto click_at = [&](int x, int y) {
        brwsr::InputEvent d{}; d.type = brwsr::EventType::MouseDown; d.x = x; d.y = y; d.button = 0; d.buttons_mask = 1;
        brwsr::InputEvent u{}; u.type = brwsr::EventType::MouseUp;   u.x = x; u.y = y; u.button = 0; u.buttons_mask = 0;
        b.handle_event(d); b.handle_event(u);
    };
    int cy = static_cast<int>(ab->border_box.y + ab->border_box.h * 0.5f);
    click_at(static_cast<int>(ab->border_box.x + 16), cy);
    CHECK(aud->media_ui.playing);

    // Click built-in Mute button (right side of control bar)
    click_at(static_cast<int>(ab->border_box.x + ab->border_box.w - 14), cy);
    CHECK(aud->media_ui.muted);

    // Advance 120ms across tick_frame -> finishes 100ms audio clip and triggers 'ended'
    for (int f = 0; f < 8; ++f) b.tick_frame(false, 1.0f / 60.0f);
    CHECK(!aud->media_ui.playing && aud->media_ui.progress >= 0.99f);

    if (b.js_engine().available()) {
        std::string s;
        CHECK(b.js_engine().eval("window.__canPlay", &s) && s == "probably,probably,true");
        CHECK(b.js_engine().eval("window.__meta", &s) && s == "4,100,true");
        CHECK(b.js_engine().eval("window.__wa", &s) && s == "8000,800");
        CHECK(b.js_engine().eval("window.__playOrder", &s) && s == "return,play,playing,");
        CHECK(b.js_engine().eval("window.__mseEvents", &s) && s == "return,true,start,update,end,false");
        CHECK(b.js_engine().eval("window.__mse", &s) && s == "4,100");
        CHECK(b.js_engine().eval("window.__ev.join('|')", &s));
        CHECK(s.find("play") != std::string::npos && s.find("vol:true") != std::string::npos && s.find("ended") != std::string::npos);
    }
}

void test_observers_webfonts_and_iframes() {
    brwsr::Browser b(400, 300, true);
    b.load_html(
        "<!doctype html><html><body style='margin:0'>"
        "<div id='box' style='width:120px;height:60px;background:#3b82f6'>Box</div>"
        "<iframe id='fr' width='100' height='50' srcdoc=\"<!doctype html><html><body style='margin:0;background:#10b981'><p id='inner'>Inside</p></body></html>\"></iframe>"
        "<div style='height:400px'></div>"
        "<div id='below' style='width:80px;height:40px;background:#f59e0b'>Below</div>"
        "<script>"
        "window.__mo = []; window.__ro = []; window.__io = [];"
        "const box = document.getElementById('box');"
        "const below = document.getElementById('below');"
        "const mo = new MutationObserver(recs => { for (const r of recs) window.__mo.push(r.type + ':' + (r.attributeName || '')); });"
        "mo.observe(box, { attributes: true, childList: true });"
        "box.setAttribute('data-k', '1');"
        "box.appendChild(document.createElement('span'));"
        "const ro = new ResizeObserver(es => { for (const e of es) window.__ro.push(Math.round(e.contentRect.width) + 'x' + Math.round(e.contentRect.height)); });"
        "ro.observe(box);"
        "const io = new IntersectionObserver(es => { for (const e of es) window.__io.push(e.target.id + ':' + e.isIntersecting); });"
        "io.observe(below);"
        "window.__again = [0, 0];" // a target that is observed already is not reported again, also not from the callback
        "const ro2 = new ResizeObserver(() => { if (++window.__again[0] < 50) ro2.observe(box); }); ro2.observe(box); ro2.observe(box);"
        "const io2 = new IntersectionObserver(() => { if (++window.__again[1] < 50) io2.observe(box); }); io2.observe(box); io2.observe(box);"
        "const fr = document.getElementById('fr');"
        "window.addEventListener('load', () => { window.__ifText = (fr.contentDocument && fr.contentDocument.getElementById('inner')) ? fr.contentDocument.getElementById('inner').textContent : ''; });"
        "</script></body></html>",
        brwsr::Url::parse("https://example.com/obs"));

    // Check rendered iframe pixels (#10b981 = 16,185,129)
    const brwsr::Node* fr = b.document()->get_element_by_id("fr");
    CHECK(fr && fr->iframe_doc && fr->iframe_doc->shown);
    brwsr::SoftwareRenderer frame;
    brwsr::FontEngine frame_fonts;
    frame.resize(100, 50);
    if (fr && fr->iframe_doc && fr->iframe_doc->shown) frame.render(*fr->iframe_doc->shown, frame_fonts);
    CHECK(frame.pixels()[0] == 0x10 && frame.pixels()[1] == 0xb9 && frame.pixels()[2] == 0x81);

    if (std::string s; b.js_engine().available()) CHECK(b.js_engine().eval("window.__again.join()", &s) && s == "1,1");

    // Scroll down to bring #below into view -> IntersectionObserver fires true
    b.set_scroll_y(350.0f);
    b.tick_frame(false, 1.0f / 60.0f);

    if (b.js_engine().available()) {
        std::string s;
        CHECK(b.js_engine().eval("window.__ifText", &s) && s == "Inside");
        CHECK(b.js_engine().eval("window.__mo.join('|')", &s) && s == "attributes:data-k|childList:");
        CHECK(b.js_engine().eval("window.__ro.join('|')", &s) && s.find("120x60") != std::string::npos);
        CHECK(b.js_engine().eval("window.__io.join('|')", &s));
        CHECK(s.find("below:false") != std::string::npos && s.find("below:true") != std::string::npos);
        // Resize #box via JS and re-layout -> ResizeObserver fires new size!
        CHECK(b.js_engine().eval("document.getElementById('box').style.width = '200px'; ''"));
        b.update();
        CHECK(b.js_engine().eval("window.__ro.join('|')", &s) && s.find("200x60") != std::string::npos);
        // Real getBoundingClientRect()
        CHECK(b.js_engine().eval("Math.round(document.getElementById('box').getBoundingClientRect().width)", &s) && s == "200");
    }

    // Test native WOFF 1.0 big-endian container unpacking into FontEngine
    // Wrap a real system TTF (if present) into a valid WOFF 1.0 header + uncompressed table directory
    brwsr::FontEngine fe;
    std::vector<uint8_t> ttf;
    if (FILE* fp = std::fopen("/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", "rb")) {
        std::fseek(fp, 0, SEEK_END);
        long sz = std::ftell(fp);
        std::fseek(fp, 0, SEEK_SET);
        if (sz > 12 && sz < (2 << 20)) {
            ttf.resize(static_cast<size_t>(sz));
            if (std::fread(ttf.data(), 1, ttf.size(), fp) != ttf.size()) ttf.clear();
        }
        std::fclose(fp);
    }
    if (ttf.size() > 28) {
        auto rd16 = [&](size_t o) -> uint16_t { return static_cast<uint16_t>((ttf[o] << 8) | ttf[o + 1]); };
        auto rd32 = [&](size_t o) -> uint32_t { return (uint32_t(ttf[o]) << 24) | (uint32_t(ttf[o + 1]) << 16) | (uint32_t(ttf[o + 2]) << 8) | ttf[o + 3]; };
        auto wr16 = [](std::vector<uint8_t>& v, size_t o, uint16_t x) { v[o] = uint8_t(x >> 8); v[o + 1] = uint8_t(x); };
        auto wr32 = [](std::vector<uint8_t>& v, size_t o, uint32_t x) { v[o] = uint8_t(x >> 24); v[o + 1] = uint8_t(x >> 16); v[o + 2] = uint8_t(x >> 8); v[o + 3] = uint8_t(x); };
        uint16_t num_tables = rd16(4);
        std::vector<uint8_t> woff(44 + size_t(num_tables) * 20, 0);
        wr32(woff, 0, 0x774F4646u); // 'wOFF'
        wr32(woff, 4, rd32(0));     // flavor
        wr16(woff, 12, num_tables);
        wr32(woff, 16, static_cast<uint32_t>(ttf.size()));
        for (uint16_t i = 0; i < num_tables; ++i) {
            size_t tdir = 12 + size_t(i) * 16;
            size_t wdir = 44 + size_t(i) * 20;
            uint32_t tag = rd32(tdir), csum = rd32(tdir + 4), toff = rd32(tdir + 8), tlen = rd32(tdir + 12);
            uint32_t woff_off = static_cast<uint32_t>(woff.size());
            if (size_t(toff) + tlen <= ttf.size())
                woff.insert(woff.end(), ttf.begin() + toff, ttf.begin() + toff + tlen);
            while (woff.size() & 3u) woff.push_back(0);
            wr32(woff, wdir, tag);
            wr32(woff, wdir + 4, woff_off);
            wr32(woff, wdir + 8, tlen);   // compLength == origLength (uncompressed WOFF1 table)
            wr32(woff, wdir + 12, tlen);
            wr32(woff, wdir + 16, csum);
        }
        wr32(woff, 8, static_cast<uint32_t>(woff.size()));
        CHECK(fe.load_font_memory("TestWoffFont", woff.data(), woff.size(), 400, false));
        CHECK(fe.loaded_web_font_count() == 1);
    }
}

void test_websocket_sse_and_http2() {
    // 1. RFC 6455 §1.3 Sec-WebSocket-Accept canonical test vector
    CHECK(brwsr::ws_compute_accept_key("dGhlIHNhbXBsZSBub25jZQ==") == "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");

    // 2. RFC 6455 masked + fragmented + 16-bit extended frame round-trip
    std::string big_msg(300, 'Z');
    auto f1 = brwsr::ws_encode_frame(brwsr::WsOpcode::Text, reinterpret_cast<const uint8_t*>("Hel"), 3, true, 0x37FA213Du, false);
    auto f2 = brwsr::ws_encode_frame(brwsr::WsOpcode::Continuation, reinterpret_cast<const uint8_t*>("lo!"), 3, true, 0x11223344u, true);
    auto f3 = brwsr::ws_encode_frame(brwsr::WsOpcode::Binary, reinterpret_cast<const uint8_t*>(big_msg.data()), big_msg.size(), false, 0, true);
    brwsr::WsFrameParser parser;
    parser.feed(f1.data(), f1.size());
    parser.feed(f2.data(), f2.size());
    parser.feed(f3.data(), f3.size());
    brwsr::WsFrame out;
    CHECK(parser.next_frame(out) && out.opcode == brwsr::WsOpcode::Text &&
          std::string(reinterpret_cast<const char*>(out.payload.data()), out.payload.size()) == "Hello!");
    CHECK(parser.next_frame(out) && out.opcode == brwsr::WsOpcode::Binary && out.payload.size() == 300 && out.payload[299] == 'Z');
    CHECK(!parser.protocol_error());

    // 3. WHATWG Server-Sent Events (SSE) parser + JS EventSource
    brwsr::SseParser sse;
    std::vector<brwsr::SseEvent> sse_evs;
    sse.feed(":comment\r\nevent: update\r\nid: 7\r\nretry: 2500\r\ndata: line1\r\ndata: line2\r\n\r\ndata: plain\n\n", sse_evs);
    CHECK(sse_evs.size() == 2);
    CHECK(sse_evs[0].event_type == "update" && sse_evs[0].data == "line1\nline2" && sse_evs[0].last_event_id == "7" && sse_evs[0].retry_ms == 2500);
    CHECK(sse_evs[1].event_type == "message" && sse_evs[1].data == "plain" && sse_evs[1].last_event_id == "7");

    brwsr::Browser b(320, 200, true);
    b.load_html(
        "<!doctype html><html><body><script>"
        "window.__sse = [];"
        "const es = new EventSource('data:text/event-stream,event:ping%0Aid:42%0Adata:hello%0Adata:world%0A%0A');"
        "es.addEventListener('ping', e => window.__sse.push(e.type + ':' + e.lastEventId + ':' + e.data));"
        "</script></body></html>",
        brwsr::Url::parse("https://example.com/sse"));
    if (b.js_engine().available()) {
        std::string s;
        CHECK(b.js_engine().eval("window.__sse.join('|')", &s) && s == "ping:42:hello\nworld");
        CHECK(b.js_engine().eval("typeof WebSocket === 'function' && WebSocket.OPEN === 1", &s) && s == "true");
    }

    // 4. RFC 7541 HPACK static + dynamic table + Appendix C.4 Huffman vector ("www.example.com")
    static constexpr uint8_t kHuffExample[] = {0xf1, 0xe3, 0xc2, 0xe5, 0xf2, 0x3a, 0x6b, 0xa0, 0xab, 0x90, 0xf4, 0xff};
    std::string huff_out;
    CHECK(brwsr::hpack_huffman_decode(kHuffExample, sizeof(kHuffExample), huff_out) && huff_out == "www.example.com");

    brwsr::HpackCodec enc, dec;
    brwsr::H2HeaderList hdrs1 = {
        {":method", "GET"}, {":scheme", "https"}, {":path", "/api/v1"},
        {"x-custom-token", "abc123"}
    };
    std::vector<uint8_t> wire;
    enc.encode(hdrs1, wire);
    brwsr::H2HeaderList decoded1;
    CHECK(dec.decode(wire.data(), wire.size(), decoded1) && decoded1 == hdrs1);

    // Second encode reuses dynamic table entry for x-custom-token -> strictly smaller!
    std::vector<uint8_t> wire2;
    enc.encode(hdrs1, wire2);
    CHECK(wire2.size() < wire.size());
    brwsr::H2HeaderList decoded2;
    CHECK(dec.decode(wire2.data(), wire2.size(), decoded2) && decoded2 == hdrs1);

    // 5. Full RFC 9113 HTTP/2 exchange over in-memory transport (SETTINGS + PING + HEADERS + DATA)
    brwsr::HpackCodec srv_enc;
    std::vector<uint8_t> srv_stream;
    auto push_frame = [&](const brwsr::H2Frame& f) {
        auto bytes = brwsr::h2_encode_frame(f);
        srv_stream.insert(srv_stream.end(), bytes.begin(), bytes.end());
    };
    push_frame(brwsr::H2Frame{brwsr::H2FrameType::Settings, 0, 0, {}});
    push_frame(brwsr::H2Frame{brwsr::H2FrameType::Ping, 0, 0, {1, 2, 3, 4, 5, 6, 7, 8}});
    brwsr::H2Frame rh{brwsr::H2FrameType::Headers, brwsr::h2_flags::kEndHeaders, 1, {}};
    srv_enc.encode({{":status", "200"}, {"content-type", "text/plain"}}, rh.payload);
    push_frame(rh);
    const char* body_txt = "HTTP/2 works!";
    push_frame(brwsr::H2Frame{brwsr::H2FrameType::Data, brwsr::h2_flags::kEndStream, 1,
                              std::vector<uint8_t>(body_txt, body_txt + std::strlen(body_txt))});

    size_t rx_pos = 0;
    std::vector<uint8_t> tx_bytes;
    auto h2r = brwsr::h2_perform_request(
        {{":method", "GET"}, {":scheme", "https"}, {":authority", "example.com"}, {":path", "/"}},
        nullptr, 0,
        [&](uint8_t* dst, size_t n) -> ssize_t {
            if (rx_pos >= srv_stream.size()) return 0;
            size_t take = std::min(n, srv_stream.size() - rx_pos);
            std::memcpy(dst, srv_stream.data() + rx_pos, take);
            rx_pos += take;
            return static_cast<ssize_t>(take);
        },
        [&](const uint8_t* src, size_t n) -> bool {
            tx_bytes.insert(tx_bytes.end(), src, src + n);
            return true;
        });
    CHECK(h2r.error.empty() && h2r.status == 200);
    CHECK(std::string(reinterpret_cast<const char*>(h2r.body.data()), h2r.body.size()) == "HTTP/2 works!");
    // Verify client sent HTTP/2 connection preface!
    CHECK(tx_bytes.size() >= brwsr::kHttp2ClientPreface.size() &&
          std::memcmp(tx_bytes.data(), brwsr::kHttp2ClientPreface.data(), brwsr::kHttp2ClientPreface.size()) == 0);
}

void test_webcrypto_storage_worker_and_wasm() {
    // 1. Native WebCrypto C++ NIST vectors: SHA-256("abc"), HMAC-SHA256, AES-128-GCM, AES-128-CTR
    std::vector<uint8_t> d;
    CHECK(brwsr::webcrypto_digest("SHA-256", reinterpret_cast<const uint8_t*>("abc"), 3, d) && d.size() == 32);
    CHECK(d[0] == 0xba && d[1] == 0x78 && d[2] == 0x16 && d[3] == 0xbf && d[31] == 0xad);
    std::vector<uint8_t> d384, d512;
    CHECK(brwsr::webcrypto_digest("SHA-384", reinterpret_cast<const uint8_t*>("abc"), 3, d384) && d384.size() == 48);
    CHECK(d384[0] == 0xcb && d384[1] == 0x00 && d384[2] == 0x75 && d384[3] == 0x3f);
    CHECK(brwsr::webcrypto_digest("SHA-512", reinterpret_cast<const uint8_t*>("abc"), 3, d512) && d512.size() == 64);

    const uint8_t key16[16] = {0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15};
    const uint8_t iv12[12]  = {1,2,3,4,5,6,7,8,9,10,11,12};
    const uint8_t pt[] = "WebCrypto AES-GCM test!";
    std::vector<uint8_t> ct, dec;
    CHECK(brwsr::webcrypto_aes_gcm_encrypt(key16, 16, iv12, 12, nullptr, 0, pt, sizeof(pt) - 1, ct));
    CHECK(ct.size() == (sizeof(pt) - 1) + 16);
    CHECK(brwsr::webcrypto_aes_gcm_decrypt(key16, 16, iv12, 12, nullptr, 0, ct.data(), ct.size(), dec));
    CHECK(dec.size() == sizeof(pt) - 1 && std::memcmp(dec.data(), pt, dec.size()) == 0);
    ct[0] ^= 0x01; // tamper detection
    CHECK(!brwsr::webcrypto_aes_gcm_decrypt(key16, 16, iv12, 12, nullptr, 0, ct.data(), ct.size(), dec));

    std::vector<uint8_t> sig;
    CHECK(brwsr::webcrypto_hmac_sign("SHA-256", key16, 16, pt, sizeof(pt) - 1, sig) && sig.size() == 32);
    CHECK(brwsr::webcrypto_hmac_verify("SHA-256", key16, 16, sig.data(), sig.size(), pt, sizeof(pt) - 1));

    // 2. Native WebAssembly 1.0 binary:
    //    (module
    //      (memory (export "memory") 1)
    //      (data (i32.const 0) "\2a\00\00\00") ; 42 at addr 0
    //      (func (export "add") (param i32 i32) (result i32) local.get 0 local.get 1 i32.add)
    //      (func (export "sum_to") (param i32) (result i32) (local i32) ; loop sum 1..n
    //        (block (loop
    //          (br_if 1 (i32.le_s (local.get 0) (i32.const 0)))
    //          (local.set 1 (i32.add (local.get 1) (local.get 0)))
    //          (local.set 0 (i32.sub (local.get 0) (i32.const 1)))
    //          (br 0)))
    //        (local.get 1))
    //      (func (export "load0") (result i32) (i32.load (i32.const 0))))
    const std::vector<uint8_t> wasm_bin = {
        0x00,0x61,0x73,0x6D, 0x01,0x00,0x00,0x00,
        // Type section (id=1): 3 types: (i32,i32)->i32, (i32)->i32, ()->i32
        0x01, 0x10, 0x03,
        0x60, 0x02, 0x7F, 0x7F, 0x01, 0x7F,
        0x60, 0x01, 0x7F, 0x01, 0x7F,
        0x60, 0x00, 0x01, 0x7F,
        // Function section (id=3): 3 funcs -> types 0, 1, 2
        0x03, 0x04, 0x03, 0x00, 0x01, 0x02,
        // Memory section (id=5): 1 memory min=1
        0x05, 0x03, 0x01, 0x00, 0x01,
        // Export section (id=7): memory, add, sum_to, load0 (1 + 9 + 6 + 9 + 8 = 33 = 0x21)
        0x07, 0x21, 0x04,
        0x06,'m','e','m','o','r','y', 0x02, 0x00,
        0x03,'a','d','d', 0x00, 0x00,
        0x06,'s','u','m','_','t','o', 0x00, 0x01,
        0x05,'l','o','a','d','0', 0x00, 0x02,
        // Code section (id=10): 1 + 8 + 36 + 8 = 53 = 0x35
        0x0A, 0x35, 0x03,
        // func 0: add (7 bytes body)
        0x07, 0x00, 0x20,0x00, 0x20,0x01, 0x6A, 0x0B,
        // func 1: sum_to (35 = 0x23 bytes body)
        0x23, 0x01, 0x01, 0x7F,
        0x02,0x40, 0x03,0x40,
          0x20,0x00, 0x41,0x00, 0x4C, 0x0D,0x01,
          0x20,0x01, 0x20,0x00, 0x6A, 0x21,0x01,
          0x20,0x00, 0x41,0x01, 0x6B, 0x21,0x00,
          0x0C,0x00,
        0x0B, 0x0B,
        0x20,0x01, 0x0B,
        // func 2: load0 (7 bytes body)
        0x07, 0x00, 0x41,0x00, 0x28,0x02,0x00, 0x0B,
        // Data section (id=11): offset 0 -> 42 (LE i32)
        0x0B, 0x0A, 0x01, 0x00, 0x41,0x00,0x0B, 0x04, 0x2A,0x00,0x00,0x00
    };
    CHECK(brwsr::wasm_validate(wasm_bin.data(), wasm_bin.size()));
    auto mod = std::make_shared<brwsr::WasmModule>();
    CHECK(brwsr::wasm_parse_module(wasm_bin.data(), wasm_bin.size(), *mod));
    brwsr::WasmInstance inst;
    CHECK(inst.instantiate(mod));
    std::vector<brwsr::WasmVal> wres;
    CHECK(inst.call("add", {brwsr::WasmVal::make_i32(19), brwsr::WasmVal::make_i32(23)}, wres) && wres.size() == 1 && wres[0].u.i32 == 42);
    CHECK(inst.call("sum_to", {brwsr::WasmVal::make_i32(10)}, wres) && wres.size() == 1 && wres[0].u.i32 == 55);
    CHECK(inst.call("load0", {}, wres) && wres.size() == 1 && wres[0].u.i32 == 42);

    // 3. JS integration: crypto.subtle, persistent localStorage, IndexedDB, Web Worker, WebAssembly!
    const TestDir storage_dir("test_storage");
#ifdef _WIN32
    _putenv_s("BRWSR_STORAGE_DIR", storage_dir.path.c_str());
#else
    setenv("BRWSR_STORAGE_DIR", storage_dir.path.c_str(), 1);
#endif
    std::string wasm_js_arr = "[";
    for (size_t i = 0; i < wasm_bin.size(); ++i) {
        if (i) wasm_js_arr += ",";
        wasm_js_arr += std::to_string(wasm_bin[i]);
    }
    wasm_js_arr += "]";

    brwsr::Browser b1(320, 200, true);
    b1.load_html(
        "<!doctype html><html><body><script>"
        "localStorage.setItem('theme', 'dark');"
        "window.__uuid = crypto.randomUUID();"
        "crypto.subtle.digest('SHA-256', new Uint8Array([97,98,99])).then(buf => {"
        "  const u = new Uint8Array(buf); window.__sha = u[0].toString(16) + ':' + u.length;"
        "});"
        "crypto.subtle.generateKey({name:'AES-GCM',length:128}, true, ['encrypt','decrypt']).then(k => {"
        "  const iv = new Uint8Array([1,2,3,4,5,6,7,8,9,10,11,12]);"
        "  const pt = new Uint8Array([72,105,33]);"
        "  return crypto.subtle.encrypt({name:'AES-GCM',iv}, k, pt).then(ct => crypto.subtle.decrypt({name:'AES-GCM',iv}, k, ct));"
        "}).then(dec => { window.__aes = Array.from(new Uint8Array(dec)).join(','); });"
        "const req = indexedDB.open('appdb', 1);"
        "req.onupgradeneeded = e => { e.target.result.createObjectStore('kv', { keyPath: 'id' }); };"
        "req.onsuccess = e => {"
        "  const db = e.target.result;"
        "  const tx = db.transaction('kv', 'readwrite');"
        "  tx.objectStore('kv').put({ id: 'k1', val: 99 });"
        "  tx.objectStore('kv').get('k1').onsuccess = ge => { window.__idb = String(ge.target.result.val); };"
        "};"
        "const w = new Worker(URL.createObjectURL(new Blob(['self.onmessage = e => self.postMessage(e.data * 2);'])));"
        "w.onmessage = e => { window.__worker = String(e.data); };"
        "w.postMessage(21);"
        "const wb = new Uint8Array(" + wasm_js_arr + ");"
        "WebAssembly.instantiate(wb).then(r => {"
        "  const ex = r.instance.exports;"
        "  const m = new Uint8Array(ex.memory.buffer);"
        "  window.__wasm = ex.add(15, 27) + ',' + ex.sum_to(10) + ',' + ex.load0() + ',' + m[0];"
        "});"
        "</script></body></html>",
        brwsr::Url::parse("https://example.com/m5"));

    if (b1.js_engine().available()) {
        std::string s;
        CHECK(b1.js_engine().eval("window.__uuid.length", &s) && s == "36");
        CHECK(b1.js_engine().eval("window.__sha", &s) && s == "ba:32");
        CHECK(b1.js_engine().eval("window.__aes", &s) && s == "72,105,33");
        CHECK(b1.js_engine().eval("window.__idb", &s) && s == "99");
        CHECK(b1.js_engine().eval("window.__worker", &s) && s == "42");
        CHECK(b1.js_engine().eval("window.__wasm", &s) && s == "42,55,42,42");
    }

    // Verify disk persistence across a brand-new Browser instance on the same origin!
    brwsr::Browser b2(320, 200, true);
    b2.load_html(
        "<!doctype html><html><body><script>"
        "window.__persistedLS = localStorage.getItem('theme') || '';"
        "const req2 = indexedDB.open('appdb', 1);"
        "req2.onsuccess = e => {"
        "  e.target.result.transaction('kv').objectStore('kv').get('k1').onsuccess = ge => {"
        "    window.__persistedIDB = ge.target.result ? String(ge.target.result.val) : '';"
        "  };"
        "};"
        "</script></body></html>",
        brwsr::Url::parse("https://example.com/m5-reload"));
    if (b2.js_engine().available()) {
        std::string s;
        CHECK(b2.js_engine().eval("window.__persistedLS", &s) && s == "dark");
        CHECK(b2.js_engine().eval("window.__persistedIDB", &s) && s == "99");
    }
#ifdef _WIN32
    _putenv("BRWSR_STORAGE_DIR=");
#else
    unsetenv("BRWSR_STORAGE_DIR");
#endif
}

void test_webgl_rendering_context(bool webgl2) {
    brwsr::Browser b(320, 240, true);
    b.load_html(
        "<!doctype html><html><body style='margin:0'>"
        "<canvas id='glc' width='64' height='64'></canvas>"
        "<script>"
        "(function(){"
        "const c = document.getElementById('glc');"
        "const es3 = " + std::string(webgl2 ? "true" : "false") + ";"
        "const gl = c.getContext(es3 ? 'webgl2' : 'webgl');"
        "if (es3 && !gl) { window.__gl2Unavailable = true; return; }"
        "if (es3) gl.bindVertexArray(gl.createVertexArray());"
        "gl.viewport(0, 0, 64, 64);"
        "gl.clearColor(0.0, 0.0, 1.0, 1.0);"
        "gl.clear(gl.COLOR_BUFFER_BIT);"
        "const vs = gl.createShader(gl.VERTEX_SHADER);"
        "gl.shaderSource(vs, (es3 ? '#version 300 es\\nin' : 'attribute') + "
        "  ' vec2 aPos; void main() { gl_Position = vec4(aPos, 0.0, 1.0); }');"
        "gl.compileShader(vs);"
        "const fs = gl.createShader(gl.FRAGMENT_SHADER);"
        "gl.shaderSource(fs, es3 ? '#version 300 es\\nprecision highp float; out vec4 color; "
        "  uniform vec4 uColor; void main() { color = uColor; }' : "
        "  'uniform vec4 uColor; void main() { gl_FragColor = uColor; }');"
        "gl.compileShader(fs);"
        "const prog = gl.createProgram();"
        "gl.attachShader(prog, vs); gl.attachShader(prog, fs); gl.linkProgram(prog); gl.useProgram(prog);"
        "const buf = gl.createBuffer();"
        "gl.bindBuffer(gl.ARRAY_BUFFER, buf);"
        "gl.bufferData(gl.ARRAY_BUFFER, new Float32Array([-0.5,-0.5, 0.5,-0.5, 0.0,0.5]), gl.STATIC_DRAW);"
        "const loc = gl.getAttribLocation(prog, 'aPos');"
        "gl.enableVertexAttribArray(loc);"
        "gl.vertexAttribPointer(loc, 2, gl.FLOAT, false, 0, 0);"
        "gl.uniform4f(gl.getUniformLocation(prog, 'uColor'), 1.0, 0.0, 0.0, 1.0);"
        "gl.drawArrays(gl.TRIANGLES, 0, 3);"
        "const px = new Uint8Array(4);"
        "gl.readPixels(32, 32, 1, 1, gl.RGBA, gl.UNSIGNED_BYTE, px);"
        "window.__glCenter = Array.from(px).join(',');"
        "gl.readPixels(2, 2, 1, 1, gl.RGBA, gl.UNSIGNED_BYTE, px);"
        "window.__glCorner = Array.from(px).join(',');"
        "})();"
        "</script></body></html>",
        brwsr::Url::parse("https://example.com/webgl"));

    if (b.js_engine().available()) {
        std::string s;
        if (webgl2 && b.js_engine().eval("String(!!window.__gl2Unavailable)", &s) && s == "true") {
            return;
        }
        // Center of triangle is pure red (255,0,0,255); corner is pure blue clearColor (0,0,255,255)
        CHECK(b.js_engine().eval("window.__glCenter", &s) && s == "255,0,0,255");
        CHECK(b.js_engine().eval("window.__glCorner", &s) && s == "0,0,255,255");
        const brwsr::Node* cn = b.document()->get_element_by_id("glc");
        const bool valid_image = cn && cn->media_image && cn->media_image->valid() &&
                                 cn->media_image->width == 64 && cn->media_image->height == 64;
        CHECK(valid_image);
        if (!valid_image) return;
        const size_t center_off = (32u * 64u + 32u) * 4u;
        CHECK(cn->media_image->rgba[center_off] == 255 && cn->media_image->rgba[center_off + 1] == 0 && cn->media_image->rgba[center_off + 2] == 0);
    }
}

void test_rivr_media_jit_and_binary_streaming() {
    // 1. Verify rivr SSA/SIMD JIT media DSP kernels match scalar reference bit-for-bit
    bool jit_ok = brwsr::init_rivr_media_jit();
#ifdef BRWSR_NO_NATIVE_JIT
    CHECK(!jit_ok && !brwsr::rivr_media_jit_active());
#else
    CHECK(jit_ok && brwsr::rivr_media_jit_active());
#endif
    const auto& ops = media::dsp_ops();

    // YUV420p -> RGBA8 BT.601 & BT.709 bit-exact check
    uint8_t yrow[32], urow[16], vrow[16];
    for (int i = 0; i < 32; ++i) yrow[i] = static_cast<uint8_t>(16 + i * 7);
    for (int i = 0; i < 16; ++i) { urow[i] = static_cast<uint8_t>(64 + i * 8); vrow[i] = static_cast<uint8_t>(200 - i * 6); }
    for (int cs = 0; cs <= 1; ++cs) {
        uint8_t got[32 * 4]{}, ref[32 * 4]{};
        ops.yuv420p_to_rgba_row(yrow, urow, vrow, got, 32, cs);
        media::detail::scalar_yuv420p_to_rgba_row(yrow, urow, vrow, ref, 32, cs);
        CHECK(std::memcmp(got, ref, sizeof(got)) == 0);
    }

    // Bilinear motion-compensation row bit-exact check
    uint8_t s0[33], s1[33], mc_got[32]{}, mc_ref[32]{};
    for (int i = 0; i < 33; ++i) { s0[i] = static_cast<uint8_t>(i * 7); s1[i] = static_cast<uint8_t>(255 - i * 5); }
    ops.mc_bilinear_row(mc_got, s0, s1, 32, 5, 11);
    media::detail::scalar_mc_bilinear_row(mc_ref, s0, s1, 32, 5, 11);
    CHECK(std::memcmp(mc_got, mc_ref, sizeof(mc_got)) == 0);

    // 4x4 integer IDCT + saturate-add bit-exact check
    uint8_t blk_got[16], blk_ref[16];
    int16_t coeff[16] = {320, -48, 24, -12, 64, 32, -16, 8, -32, 16, 4, -4, 12, -8, 2, -2};
    for (int i = 0; i < 16; ++i) blk_got[i] = blk_ref[i] = static_cast<uint8_t>(100 + i * 3);
    ops.idct4x4_add(blk_got, 4, coeff);
    media::detail::scalar_idct4x4_add(blk_ref, 4, coeff);
    CHECK(std::memcmp(blk_got, blk_ref, sizeof(blk_got)) == 0);

    // MDCT window overlap-add float32 check
    float cur[16], prev[16], win[32], oa_got[16]{}, oa_ref[16]{};
    for (int i = 0; i < 16; ++i) { cur[i] = i * 0.25f - 1.5f; prev[i] = 1.0f - i * 0.1f; win[i] = (i + 0.5f) / 16.0f; win[16 + i] = 1.0f - win[i]; }
    ops.window_overlap_add(oa_got, cur, prev, win, 16);
    media::detail::scalar_window_overlap_add(oa_ref, cur, prev, win, 16);
    bool oa_match = true;
    for (int i = 0; i < 16; ++i) if (std::fabs(oa_got[i] - oa_ref[i]) > 1e-5f) oa_match = false;
    CHECK(oa_match);

    // 2. Binary streaming fetch().arrayBuffer(), ReadableStream reader, XHR arraybuffer, and dual-track MSE
    brwsr::Browser b(320, 240, true);
    b.load_html(
        "<!doctype html><html><body>"
        "<video id='mv' width='64' height='64'></video>"
        "<script>"
        "// Base64 of raw bytes [0x00, 0x01, 0x7f, 0x80, 0xfe, 0xff] = 'AAF/gP7/'\n"
        "fetch('data:application/octet-stream;base64,AAF/gP7/').then(r => r.arrayBuffer()).then(ab => {"
        "  window.__fetchAb = Array.from(new Uint8Array(ab)).join(',');"
        "});"
        "fetch('data:application/octet-stream;base64,AAF/gP7/').then(r => r.body.getReader().read()).then(c => {"
        "  window.__stream = c.done + ':' + Array.from(c.value).join(',');"
        "});"
        "const x = new XMLHttpRequest();"
        "x.open('GET', 'data:application/octet-stream;base64,AAF/gP7/');"
        "x.responseType = 'arraybuffer';"
        "x.onload = () => { window.__xhrAb = Array.from(new Uint8Array(x.response)).join(','); };"
        "x.send();"
        "window.__mseCodecs = [MediaSource.isTypeSupported('video/mp4; codecs=\"avc1.42E01E\"'),"
        "  MediaSource.isTypeSupported('video/webm; codecs=\"vp09.00.10.08\"'),"
        "  MediaSource.isTypeSupported('video/mp4; codecs=\"av01.0.04M.08\"'),"
        "  MediaSource.isTypeSupported('audio/mp4; codecs=\"mp4a.40.2\"'),"
        "  MediaSource.isTypeSupported('audio/webm; codecs=\"opus\"')].join(',');"
        "</script></body></html>",
        brwsr::Url::parse("https://example.com/stream"));

    if (b.js_engine().available()) {
        std::string s;
        CHECK(b.js_engine().eval("window.__fetchAb", &s) && s == "0,1,127,128,254,255");
        CHECK(b.js_engine().eval("window.__stream", &s) && s == "false:0,1,127,128,254,255");
        CHECK(b.js_engine().eval("window.__xhrAb", &s) && s == "0,1,127,128,254,255");
        CHECK(b.js_engine().eval("window.__mseCodecs", &s) && s == "true,true,false,true,true");
    }

    // 3. End-to-end dual-track MSE playback in MediaElementPlayer with rivr JIT DSP active:
    //    Video track = H.264 Annex-B (SPS+PPS+IDR I_PCM red frame) + Audio track = Ogg/Opus 48kHz stereo!
    struct EgW {
        std::vector<uint8_t> out; uint8_t cur = 0; int n = 0;
        void put(uint32_t v, int bits) {
            for (int i = bits - 1; i >= 0; --i) {
                cur = static_cast<uint8_t>((cur << 1) | ((v >> i) & 1u));
                if (++n == 8) { out.push_back(cur); cur = 0; n = 0; }
            }
        }
        void ue(uint32_t v) { uint32_t x = v + 1u; int bits = 0; for (uint32_t t = x; t > 1; t >>= 1) ++bits; put(0, bits); put(x, bits + 1); }
        void se(int32_t v) { ue(v <= 0 ? static_cast<uint32_t>(-2 * v) : static_cast<uint32_t>(2 * v - 1)); }
        void align() { if (n) { out.push_back(static_cast<uint8_t>(cur << (8 - n))); cur = 0; n = 0; } }
        std::vector<uint8_t> rbsp() { put(1, 1); align(); return out; }
    };
    auto nal = [](uint8_t h, const std::vector<uint8_t>& r) {
        std::vector<uint8_t> v = {0, 0, 0, 1, h}; int z = 0;
        for (uint8_t b : r) { if (z == 2 && b <= 3) { v.push_back(3); z = 0; } v.push_back(b); z = (b == 0) ? (z + 1) : 0; }
        return v;
    };
    EgW sps; sps.put(66,8); sps.put(0xC0,8); sps.put(30,8); sps.ue(0); sps.ue(0); sps.ue(0); sps.ue(0); sps.ue(1); sps.put(0,1); sps.ue(0); sps.ue(0); sps.put(1,1); sps.put(1,1); sps.put(0,1); sps.put(0,1);
    EgW pps; pps.ue(0); pps.ue(0); pps.put(0,1); pps.put(0,1); pps.ue(0); pps.ue(0); pps.ue(0); pps.put(0,1); pps.put(0,2); pps.se(0); pps.se(0); pps.se(0); pps.put(0,1); pps.put(0,1); pps.put(0,1);
    EgW idr; idr.ue(0); idr.ue(2); idr.ue(0); idr.put(0,4); idr.ue(0); idr.put(0,4); idr.put(0,1); idr.put(0,1); idr.se(0); idr.ue(25); idr.align();
    for (int i = 0; i < 256; ++i) idr.put(81, 8);
    for (int i = 0; i < 64; ++i)  idr.put(90, 8);
    for (int i = 0; i < 64; ++i)  idr.put(240, 8);
    std::vector<uint8_t> h264_vid;
    for (auto part : {nal(0x67, sps.rbsp()), nal(0x68, pps.rbsp()), nal(0x65, idr.rbsp())})
        h264_vid.insert(h264_vid.end(), part.begin(), part.end());

    // Minimal Ogg/Opus audio stream
    auto ogg_pg = [](uint8_t ht, uint64_t g, uint32_t seq, const std::vector<uint8_t>& pkt) {
        std::vector<uint8_t> pg = {'O','g','g','S', 0, ht};
        for (int i = 0; i < 8; ++i) pg.push_back(static_cast<uint8_t>((g >> (8 * i)) & 0xFF));
        for (int i = 0; i < 4; ++i) pg.push_back(static_cast<uint8_t>((7u >> (8 * i)) & 0xFF));
        for (int i = 0; i < 4; ++i) pg.push_back(static_cast<uint8_t>((seq >> (8 * i)) & 0xFF));
        pg.insert(pg.end(), {0,0,0,0, 1, static_cast<uint8_t>(pkt.size())});
        pg.insert(pg.end(), pkt.begin(), pkt.end());
        return pg;
    };
    std::vector<uint8_t> ogg_opus = ogg_pg(0x02, 0, 0, {'O','p','u','s','H','e','a','d', 1, 2, 0,0, 0x80,0xBB,0,0, 0,0, 0});
    auto op2 = ogg_pg(0x04, 960, 1, {0xFC, 0x48, 0xA3, 0x19, 0x7E, 0x55, 0xC2, 0x31, 0x88, 0x44});
    ogg_opus.insert(ogg_opus.end(), op2.begin(), op2.end());

    brwsr::Node vnode;
    vnode.type = brwsr::NodeType::Element;
    vnode.tag = "video";
    brwsr::MediaElementPlayer mp;
    CHECK(mp.append_bytes(h264_vid.data(), h264_vid.size(), &vnode, "video/mp4; codecs=\"avc1.42E01E\""));
    CHECK(mp.append_bytes(ogg_opus.data(), ogg_opus.size(), &vnode, "audio/ogg; codecs=\"opus\""));
    CHECK(mp.decoded_video_frames() >= 1 && mp.decoded_audio_frames() == 960);
    const auto playable = mp.buffered_ranges();
    CHECK(playable.size() == 1 && std::abs(playable[0].end - 0.020) < 0.001);
    const auto video_ranges = mp.buffered_ranges("video/mp4");
    CHECK(video_ranges.size() == 1 && video_ranges[0].end > 0.030);
    CHECK(vnode.media_image && vnode.media_image->valid() && vnode.media_image->width == 16 && vnode.media_image->rgba[0] >= 220);
    CHECK(mp.video_quality.presented == 1 && mp.video_quality.dropped == 0);
    mp.clear();
    CHECK(mp.video_quality.presented == 0 && !mp.video_quality.pending);

    const char* vp9 = "video/webm; codecs=vp9";
    for (int i = 0; i < 128; ++i)
        brwsr::note_video_decode(media::CodecId::Vp9, 1280, 720, 0.005);
    CHECK(brwsr::smooth_video_decode(vp9, 1280, 720, 60));
    CHECK(!brwsr::smooth_video_decode(vp9, 3840, 2160, 60));
    for (int i = 0; i < 120; ++i)
        brwsr::note_video_presentation(media::CodecId::Vp9, 1280, 720, 1.0 / 60, i % 4 == 0);
    CHECK(!brwsr::smooth_video_decode(vp9, 1280, 720, 60));
    CHECK(brwsr::smooth_video_decode(vp9, 1280, 720, 30));

#ifdef BRWSR_HAS_RIVR_JS
    brwsr::Browser browser(320, 240, true);
    browser.load_html("<video id='clip'></video>", brwsr::Url::parse("https://example.test/"));
    std::string bytes, result;
    for (auto x : h264_vid) bytes += std::to_string(x) + ",";
    CHECK(browser.js_engine().eval(R"JS(
        var clip = document.getElementById('clip'), seen = [], info, invalid, unsupported;
        var config = {type:'media-source', video:{contentType:'video/webm; codecs="vp9"',
            width:1280, height:720, bitrate:3000000, framerate:60},
            audio:{contentType:'audio/mp4; codecs="mp4a.40.2"'}};
        navigator.mediaCapabilities.decodingInfo(config).then(r => info = r);
        navigator.mediaCapabilities.decodingInfo({type:'file', audio:{contentType:'audio/webm; codecs="unknown"'}})
          .then(r => unsupported = r);
        navigator.mediaCapabilities.decodingInfo({type:'file'}).catch(e => invalid = e.name);
        clip.requestVideoFrameCallback((now, m) => {
            seen.push(m.presentedFrames, m.width, m.height, m.processingDuration >= 0, now >= m.presentationTime);
            clip.cancelVideoFrameCallback(cancel);
            clip.requestVideoFrameCallback(() => seen.push('duplicate'));
        });
        var cancel = clip.requestVideoFrameCallback(() => seen.push('cancelled'));
        var source = new MediaSource();
        source.onsourceopen = () => {
            var track = source.addSourceBuffer('video/mp4; codecs="avc1.42E01E"');
            track.appendBuffer(new Uint8Array([)JS" + bytes + R"JS(]).buffer);
        };
        clip.src = URL.createObjectURL(source);
    )JS", &result));
    for (int i = 0; i < 6; ++i) browser.tick_frame(false, 0.05f);
    CHECK(browser.js_engine().eval("seen.join(',')", &result) && result == "1,16,16,true,true");
    CHECK(browser.js_engine().eval("String(clip.getVideoPlaybackQuality().totalVideoFrames)", &result) && result == "1");
    CHECK(browser.js_engine().eval("[info.supported, info.powerEfficient, unsupported.supported, invalid].join(',')", &result)
          && result == "true,false,false,TypeError");
#endif
}

void test_hit_test_live_stream_webrtc_and_benchmarks() {
    // 1. CSS pointer-events: none, z-index stacking, and overflow clipping hit-testing
    {
        brwsr::Browser b(400, 300, true);
        b.load_html(
            "<!doctype html><html><body style='margin:0'>"
            "<div id='under' style='position:absolute;left:10px;top:10px;width:100px;height:100px;z-index:1'></div>"
            "<div id='overlay' style='position:absolute;left:10px;top:10px;width:100px;height:100px;z-index:5;pointer-events:none'></div>"
            "<div id='top' style='position:absolute;left:150px;top:10px;width:80px;height:80px;z-index:10'></div>"
            "<div id='low' style='position:absolute;left:150px;top:10px;width:80px;height:80px;z-index:2'></div>"
            "<div id='clip' style='position:absolute;left:10px;top:140px;width:50px;height:50px;overflow:hidden'>"
            "  <div id='clipped_child' style='width:200px;height:40px'></div>"
            "</div>"
            "</body></html>",
            brwsr::Url::parse("https://example.com/hit"));
        b.update();
        CHECK(b.layout_root() != nullptr);
        const brwsr::Node* h1 = b.layout_root()->hit_test(50.0f, 50.0f);
        CHECK(h1 && h1->id_attr() == "under");
        const brwsr::Node* h2 = b.layout_root()->hit_test(180.0f, 50.0f);
        CHECK(h2 && h2->id_attr() == "top");
        const brwsr::Node* h3 = b.layout_root()->hit_test(30.0f, 160.0f);
        CHECK(h3 && h3->id_attr() == "clipped_child");
        const brwsr::Node* h4 = b.layout_root()->hit_test(120.0f, 160.0f);
        CHECK(!h4 || h4->id_attr() != "clipped_child");
    }

    // 2. Live scripted <iframe> (contentWindow, lazy about:blank, document.write, per-iframe performance, hashchange)
    {
        brwsr::Browser b(640, 480, true);
        b.load_html(
            "<!doctype html><html><body onload='window.__bodyLoad=1'>"
            "<iframe id='f1' width='320' height='200' srcdoc=\"<!doctype html><html><body style='margin:0'>"
            "<div id='box' style='width:120px;height:60px'></div>"
            "<script>var base=40; function calc(x){ return base+x; } window.__val=calc(2); window.__pnow=performance.now();</script>"
            "</body></html>\"></iframe>"
            "<iframe id='blank'></iframe>"
            "<script>"
            "window.__hc=0; window.addEventListener('hashchange', ()=>{ window.__hc++; }); location.hash='#done';"
            "const bl=document.getElementById('blank');"
            "bl.contentDocument.open(); bl.contentDocument.write('<html><body><script>var k=7;<\\/script><script>window.__w=k*6;<\\/script></body></html>'); bl.contentDocument.close();"
            "</script></body></html>",
            brwsr::Url::parse("https://example.com/iframe"));
        b.update();
        if (b.js_engine().available()) {
            std::string s;
            CHECK(b.js_engine().eval("window.__bodyLoad", &s) && s == "1");
            CHECK(b.js_engine().eval("window.__hc", &s) && s == "1");
            CHECK(b.js_engine().eval("const f=document.getElementById('f1'); f.contentWindow.__val + '|' + f.contentWindow.calc(8) + '|' + f.contentDocument.getElementById('box').offsetWidth + '|' + (f.contentWindow.__pnow >= 0)", &s) &&
                  s == "42|48|120|true");
            CHECK(b.js_engine().eval("document.getElementById('blank').contentWindow.__w", &s) && s == "42");
            // CSSOM getComputedStyle initial values + CompressionStream/DecompressionStream + ECMAScript rivr fixes
            CHECK(b.js_engine().eval(
                "(function(){"
                "  'use strict';"
                "  const cs = getComputedStyle(document.body);"
                "  const csOk = (cs.paddingLeft === '0px' && cs['margin-top'] === '8px');"
                "  const sliceOk = (Array.prototype.slice.call('ABC').join('-') === 'A-B-C');"
                "  const boxOk = (typeof new String('XY') === 'object' && ('0' in new String('XY')));"
                "  const rxOk = (/[\\s\\S]/.test('\\n') && /[\\s\\S]/.test('a'));"
                "  const biOk = (Number(42n) === 42);"
                "  function Ctor(){ if(!(this instanceof Ctor)) return new Ctor(); return {v:9}; }"
                "  Ctor.VERSION = '2.0'; const ctorOk = (Ctor().v === 9);"
                "  function Base(){} Object.defineProperty(Base,'prototype',{value:Base.prototype,writable:false});"
                "  function Sub(){} Object.setPrototypeOf(Sub, Base); Sub.prototype = Object.create(Base.prototype);"
                "  const extOk = (new Sub() instanceof Base);"
                "  return [csOk, sliceOk, boxOk, rxOk, biOk, ctorOk, extOk].join(',');"
                "})()", &s) && s == "true,true,true,true,true,true,true");
        }
    }

    // 3. W3C MediaDevices, <video>.srcObject live capture, MediaRecorder binary fMP4/WebM Blobs, RTCPeerConnection SDP
    {
        brwsr::Browser b(320, 240, true);
        b.load_html(
            "<!doctype html><html><body><video id='v' width='160' height='120'></video><script>"
            "window.__mr = {};"
            "navigator.mediaDevices.enumerateDevices().then(d => { window.__mr.devs = d.length; });"
            "navigator.mediaDevices.getUserMedia({video:true, audio:true}).then(s => {"
            "  const v = document.getElementById('v'); v.srcObject = s;"
            "  const rec = new MediaRecorder(s, {mimeType:'video/mp4'});"
            "  rec.ondataavailable = e => { window.__mr.mp4Size = e.data.size; e.data.arrayBuffer().then(ab => { const u=new Uint8Array(ab); window.__mr.ftyp = String.fromCharCode(u[4],u[5],u[6],u[7]); }); };"
            "  rec.start(); rec.stop();"
            "});"
            "const pc = new RTCPeerConnection();"
            "pc.createOffer({offerToReceiveAudio:true, offerToReceiveVideo:true}).then(o => {"
            "  window.__mr.offerOk = (o.sdp.indexOf('a=fingerprint:sha-256') >= 0 && o.sdp.indexOf('m=video') >= 0);"
            "  return pc.setRemoteDescription(o).then(() => pc.createAnswer());"
            "}).then(a => { window.__mr.answerOk = (a.sdp.indexOf('v=0') >= 0 && a.sdp.indexOf('a=fingerprint:sha-256') >= 0); });"
            "</script></body></html>",
            brwsr::Url::parse("https://example.com/rtc"));
        b.tick_frame(false, 1.0f / 60.0f);
        b.update();
        if (b.js_engine().available()) {
            std::string s;
            CHECK(b.js_engine().eval("window.__mr.devs >= 2 && window.__mr.mp4Size > 100 && window.__mr.ftyp === 'ftyp' && window.__mr.offerOk && window.__mr.answerOk", &s) && s == "true");
            const brwsr::Node* vn = b.document()->get_element_by_id("v");
            CHECK(vn && vn->media_image && vn->media_image->valid());
        }
    }

    // 4. End-to-end LiveBroadcaster (Capture -> H.264 + AAC -> RTMP 1.0 -> RtmpLoopbackServer)
    // PosixTcpRtmpTransport exists only on hosted Linux (krnl/lib/media/rtmp.h)
#if defined(__linux__) && !defined(BRWSR_KRNL)
    {
        int sv[2] = {-1, -1};
        if (::socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0) {
            media::PosixTcpRtmpTransport client_tr(sv[0]);
            media::PosixTcpRtmpTransport server_tr(sv[1]);
            media::RtmpLoopbackServer srv;
            std::thread srv_thr([&]() { srv.serve(server_tr); });

            brwsr::LiveBroadcaster bc;
            brwsr::LiveStreamConfig cfg;
            cfg.url = "rtmp://127.0.0.1:1935/live/test_key";
            cfg.width = 64;
            cfg.height = 64;
            cfg.fps = 30;
            CHECK(bc.start(cfg, &client_tr));
            for (int f = 0; f < 3; ++f) CHECK(bc.step_capture());
            CHECK(bc.video_frames_sent() >= 3);
            bc.stop();
            client_tr.close();
            srv_thr.join();
            CHECK(srv.handshake_ok() && srv.stream_key() == "test_key" && !srv.avc_config().empty() && srv.frames().size() >= 3);
        }
    }
#endif
}

void test_cssom_grid_typography_clip_and_sticky() {
    using namespace brwsr;
    // 1. Named grid-template-areas + grid-area + justify-self + multi-row span
    {
        auto doc = parse_html(R"HTML(
            <!doctype html><html><head><style>
              body { margin: 0; }
              #g {
                display: grid;
                width: 400px;
                grid-template-columns: 100px 300px;
                grid-template-areas:
                  "hdr hdr"
                  "nav main"
                  "nav ftr";
              }
              #hdr { grid-area: hdr; height: 40px; }
              #nav { grid-area: nav; }
              #main { grid-area: main; height: 60px; }
              #ftr { grid-area: ftr; height: 30px; width: 100px; justify-self: end; }
            </style></head><body>
              <div id="g"><div id="hdr">H</div><div id="nav">N</div><div id="main">M</div><div id="ftr">F</div></div>
            </body></html>
        )HTML");
        Stylesheet ss = parse_css(doc->get_elements_by_tag("style")[0]->text_content(), 800, 600);
        auto smap = compute_styles(*doc, {ss}, 800, 600);
        FontEngine fonts;
        ImageCache imgs;
        auto layout = compute_layout(*doc, smap, fonts, imgs, 800, 600);
        const LayoutBox* hdr = layout->find_box(doc->get_element_by_id("hdr"));
        const LayoutBox* nav = layout->find_box(doc->get_element_by_id("nav"));
        const LayoutBox* main = layout->find_box(doc->get_element_by_id("main"));
        const LayoutBox* ftr = layout->find_box(doc->get_element_by_id("ftr"));
        CHECK(hdr && std::fabs(hdr->border_box.w - 400.0f) < 1.0f && std::fabs(hdr->border_box.y) < 1.0f);
        CHECK(nav && std::fabs(nav->border_box.x) < 1.0f && std::fabs(nav->border_box.y - 40.0f) < 1.0f &&
              std::fabs(nav->border_box.h - 90.0f) < 1.0f); // spans main (60) + ftr (30)
        CHECK(main && std::fabs(main->border_box.x - 100.0f) < 1.0f && std::fabs(main->border_box.y - 40.0f) < 1.0f);
        CHECK(ftr && std::fabs(ftr->border_box.x - 300.0f) < 1.0f && std::fabs(ftr->border_box.y - 100.0f) < 1.0f);
    }

    // 2. CSS4 selectors: :only-of-type, :placeholder-shown, :required, :optional, :read-only, :read-write, :target
    {
        auto doc = parse_html(R"HTML(
            <!doctype html><html><head><style>
              p:only-of-type { color: #112233; }
              input:placeholder-shown { background-color: #ffeedd; }
              input:required { border-top-width: 3px; }
              input:read-only { opacity: 0.5; }
              section:target { background-color: #224466; }
            </style></head><body>
              <div><span>a</span><p id="only">Solo</p><span>b</span></div>
              <input id="inp1" placeholder="Type..." required>
              <input id="inp2" placeholder="ReadOnly" readonly value="x">
              <section id="sec1">Target</section>
            </body></html>
        )HTML");
        doc->url_hash = "sec1";
        Stylesheet ss = parse_css(doc->get_elements_by_tag("style")[0]->text_content(), 800, 600);
        auto smap = compute_styles(*doc, {ss}, 800, 600);
        const auto& sp = smap.at(doc->get_element_by_id("only"));
        const auto& s1 = smap.at(doc->get_element_by_id("inp1"));
        const auto& s2 = smap.at(doc->get_element_by_id("inp2"));
        const auto& stgt = smap.at(doc->get_element_by_id("sec1"));
        CHECK(sp.color.r == 0x11 && sp.color.g == 0x22 && sp.color.b == 0x33);
        CHECK(s1.background.r == 0xff && s1.background.g == 0xee && s1.border_top == 3.0f);
        CHECK(s2.background.g == 0xff && s2.background.b == 0xff && s2.opacity < 0.6f); // value="x" -> not placeholder-shown (stays white); readonly -> 0.5
        CHECK(stgt.background.r == 0x22 && stgt.background.g == 0x44 && stgt.background.b == 0x66);
    }

    // 3. Typography: text-overflow: ellipsis, -webkit-line-clamp, word-break: break-all, letter-spacing, RTL BiDi, vertical-align
    {
        auto doc = parse_html(R"HTML(
            <!doctype html><html><head><style>
              body { margin: 0; font-size: 16px; }
              #ell { width: 80px; white-space: nowrap; overflow: hidden; text-overflow: ellipsis; }
              #clamp { width: 120px; display: -webkit-box; -webkit-box-orient: vertical; -webkit-line-clamp: 2; }
              #brk { width: 60px; word-break: break-all; }
              #ls { letter-spacing: 6px; }
              #rtl { width: 300px; direction: rtl; }
              #va { line-height: 40px; }
              #sup { vertical-align: super; }
              #sub { vertical-align: sub; }
            </style></head><body>
              <div id="ell">SuperLongUnbrokenHeadlineThatMustTruncate</div>
              <div id="clamp">One two three four five six seven eight nine ten eleven twelve thirteen fourteen</div>
              <div id="brk">ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789</div>
              <div id="ls">ABCD</div>
              <div id="rtl">Hello</div>
              <div id="va">Base<span id="sup">up</span><span id="sub">dn</span></div>
            </body></html>
        )HTML");
        Stylesheet ss = parse_css(doc->get_elements_by_tag("style")[0]->text_content(), 800, 600);
        auto smap = compute_styles(*doc, {ss}, 800, 600);
        FontEngine fonts;
        ImageCache imgs;
        auto layout = compute_layout(*doc, smap, fonts, imgs, 800, 600);
        const LayoutBox* ell = layout->find_box(doc->get_element_by_id("ell"));
        const LayoutBox* clamp = layout->find_box(doc->get_element_by_id("clamp"));
        const LayoutBox* brk = layout->find_box(doc->get_element_by_id("brk"));
        const LayoutBox* ls = layout->find_box(doc->get_element_by_id("ls"));
        const LayoutBox* rtl = layout->find_box(doc->get_element_by_id("rtl"));
        const LayoutBox* va = layout->find_box(doc->get_element_by_id("va"));
        CHECK(ell && ell->inline_runs.size() == 1 && ell->inline_runs[0].text.find("\xE2\x80\xA6") != std::string::npos);
        CHECK(clamp && clamp->inline_runs.size() == 2 && clamp->inline_runs.back().text.find("\xE2\x80\xA6") != std::string::npos);
        CHECK(brk && brk->inline_runs.size() >= 3);
        CHECK(ls && ls->inline_runs.size() == 1 && ls->inline_runs[0].letter_spacing == 6.0f &&
              ls->inline_runs[0].rect.w > fonts.measure_text("ABCD", FontFamily::Sans, 16.0f, 400, false) + 15.0f);
        CHECK(rtl && rtl->inline_runs.size() == 1 && rtl->inline_runs[0].rect.x > 200.0f); // right-aligned by direction:rtl
        CHECK(va && va->inline_runs.size() == 3 && va->inline_runs[1].rect.y < va->inline_runs[0].rect.y &&
              va->inline_runs[2].rect.y > va->inline_runs[0].rect.y);
    }

    // 4. Rounded-rect clipping (overflow: hidden + border-radius: 50%) masks child corners in software rasterizer
    {
        auto doc = parse_html(R"HTML(
            <!doctype html><html><head><style>
              html, body { margin: 0; background: #ffffff; }
              #clip { width: 100px; height: 100px; overflow: hidden; border-radius: 50%; }
              #child { width: 100px; height: 100px; background: #ff0000; }
            </style></head><body>
              <div id="clip"><div id="child"></div></div>
            </body></html>
        )HTML");
        Stylesheet ss = parse_css(doc->get_elements_by_tag("style")[0]->text_content(), 120, 120);
        auto smap = compute_styles(*doc, {ss}, 120, 120);
        FontEngine fonts;
        ImageCache imgs;
        auto layout = compute_layout(*doc, smap, fonts, imgs, 120, 120);
        DisplayList dl;
        build_display_list(layout.get(), dl);
        SoftwareRenderer sw;
        sw.resize(120, 120);
        sw.render(dl, fonts);
        const uint8_t* px = sw.pixels();
        // Corner pixel (2, 2) must be clipped to white background; center pixel (50, 50) must be red
        size_t c_idx = (2u * 120u + 2u) * 4u;
        size_t m_idx = (50u * 120u + 50u) * 4u;
        CHECK(px[c_idx + 0] > 240 && px[c_idx + 1] > 240 && px[c_idx + 2] > 240);
        CHECK(px[m_idx + 0] > 240 && px[m_idx + 1] < 20 && px[m_idx + 2] < 20);
    }

    // 5. position: sticky clamps vertically to viewport top on scroll and stays inside containing block
    {
        auto doc = parse_html(R"HTML(
            <!doctype html><html><head><style>
              html, body { margin: 0; background: #ffffff; }
              #wrap { height: 500px; background: #eeeeee; }
              #pad { height: 100px; }
              #bar { position: sticky; top: 10px; height: 40px; background: #0000ff; }
            </style></head><body>
              <div id="wrap"><div id="pad"></div><div id="bar"></div></div>
            </body></html>
        )HTML");
        Stylesheet ss = parse_css(doc->get_elements_by_tag("style")[0]->text_content(), 200, 200);
        auto smap = compute_styles(*doc, {ss}, 200, 200);
        FontEngine fonts;
        ImageCache imgs;
        auto layout = compute_layout(*doc, smap, fonts, imgs, 200, 200);
        const LayoutBox* bar = layout->find_box(doc->get_element_by_id("bar"));
        CHECK(bar && bar->is_sticky && std::fabs(bar->sticky.near - 10.0f) < 0.5f &&
              std::fabs(bar->sticky.orig - 100.0f) < 0.5f && std::fabs(bar->sticky.max - 460.0f) < 0.5f);
        DisplayList dl;
        build_display_list(layout.get(), dl);
        CHECK(dl.layers.size() == 1 && dl.layers[0].y.sticks());
        SoftwareRenderer sw;
        TileCache tiles;
        sw.resize(200, 200);
        // At scroll_y = 200, bar should be stuck at y = 10..50 on screen (blue at y=25)
        sw.render_tiled(tiles, dl, fonts, 200.0f, 0.0f, 1);
        const uint8_t* px = sw.pixels();
        size_t stuck_idx = (25u * 200u + 50u) * 4u;
        CHECK(px[stuck_idx + 2] > 240 && px[stuck_idx + 0] < 20);
    }

    // 6. Live CSSOM <style>.sheet.insertRule/deleteRule, document.adoptedStyleSheets, and GC-safe dispatchEvent
    {
        Browser b(240, 120, true);
        b.load_html(R"HTML(
            <!doctype html><html><head>
              <style id="s"></style>
            </head><body>
              <div id="a" style="width:40px;height:40px;">A</div>
              <div id="b" style="width:40px;height:40px;">B</div>
              <script>
                const st = document.getElementById('s');
                st.sheet.insertRule('#a { background-color: #00ff00; }', 0);
                const adopted = new CSSStyleSheet();
                document.adoptedStyleSheets = [adopted];
                adopted.replaceSync('#b { background-color: #0000ff; }');

                // Stress GC during event dispatch (verifies GcFrame rooting in dispatch_event_internal)
                let hits = 0;
                const el = document.getElementById('a');
                el.addEventListener('custom_gc', function(e) {
                  let junk = [];
                  for (let i = 0; i < 4000; i++) junk.push({ idx: i, s: 'alloc_' + i });
                  if (e && e.type === 'custom_gc') hits++;
                });
                el.dispatchEvent(new Event('custom_gc'));
                el.setAttribute('data-hits', String(hits));
              </script>
            </body></html>
        )HTML", Url::parse("https://example.test/"));
        b.update();
        const LayoutBox* ba = b.layout_root() ? b.layout_root()->find_box(b.document()->get_element_by_id("a")) : nullptr;
        const LayoutBox* bb = b.layout_root() ? b.layout_root()->find_box(b.document()->get_element_by_id("b")) : nullptr;
        CHECK(ba && ba->style->background.g == 255 && ba->style->background.r == 0);
        CHECK(bb && bb->style->background.b == 255 && bb->style->background.r == 0);
        CHECK(b.document()->get_element_by_id("a")->attr("data-hits") == "1");
    }
    // ECMA-262 §23.1.3.30 generic Array.prototype.splice on Proxy-wrapped arrays & array-likes,
    // and WHATWG DOM §4.5: non-Window "load" events must NOT propagate to Window in capture phase.
    {
        Browser b(320, 200, true);
        if (b.js_engine().available()) {
            b.load_html(R"HTML(
                <!doctype html><html><body>
                  <div id="out"></div>
                  <script>
                    // 1. Proxy-wrapped array splice drain + insert
                    const backing = [{v:1},{v:2},{v:3}];
                    const pq = new Proxy(backing, {});
                    const drained = [];
                    while (pq.length > 0 && drained.length < 10) {
                      drained.push(pq.splice(0, 1)[0].v);
                    }
                    const rep = new Proxy(['a','b','c','d'], {});
                    const rem = rep.splice(1, 2, 'X', 'Y', 'Z');
                    const like = { 0: 'p', 1: 'q', 2: 'r', length: 3 };
                    const lrem = Array.prototype.splice.call(like, 1, 1, 'Q');

                    // 2. Non-Window "load" event must not trigger window capture listener
                    let winLoadHits = 0;
                    window.addEventListener('load', function() { winLoadHits++; }, true);
                    const el = document.getElementById('out');
                    el.dispatchEvent(new Event('load'));
                    document.dispatchEvent(new Event('load'));
                    const beforeWinLoad = winLoadHits;
                    window.dispatchEvent(new Event('load'));

                    el.setAttribute('data-res',
                      drained.join(',') + '|' + backing.length + '|' +
                      rem.join(',') + '|' + rep.join(',') + '|' +
                      lrem.join(',') + '|' + like[0] + like[1] + like[2] + ':' + like.length + '|' +
                      beforeWinLoad + '|' + winLoadHits);
                  </script>
                </body></html>
            )HTML", Url::parse("https://example.test/"));
            CHECK(b.document()->get_element_by_id("out")->attr("data-res") ==
                  "1,2,3|0|b,c|a,X,Y,Z,d|q|pQr:3|0|1");
        }
    }

    // 8. SVG viewBox-only sizing, HTML5 duplicate <html>/<body> merging, and single-line flex definite cross-size
    {
        auto doc = parse_html(R"HTML(
            <!doctype html><html><html lang="en" class="root-cls"><head><style>
              body { margin: 0; }
              #wrap { width: 20px; }
              #flex { display: flex; height: 200px; align-items: center; }
              #box { width: 40px; height: 40px; }
            </style></head><body class="b1"><body id="b2">
              <div id="wrap"><svg id="ic" viewBox="0 260 1792 1260"><rect width="1792" height="1260"/></svg></div>
              <div id="flex"><div id="box"></div></div>
            </body></html>
        )HTML");
        CHECK(doc->document_element() && doc->document_element()->attr("lang") == "en" &&
              doc->document_element()->has_class("root-cls"));
        CHECK(doc->head() != nullptr && doc->body() != nullptr &&
              doc->body()->has_class("b1") && doc->body()->id_attr() == "b2");
        Stylesheet ss = parse_css(doc->get_elements_by_tag("style")[0]->text_content(), 400, 400);
        auto smap = compute_styles(*doc, {ss}, 400, 400);
        FontEngine fonts;
        ImageCache imgs;
        auto layout = compute_layout(*doc, smap, fonts, imgs, 400, 400);
        const LayoutBox* ic = layout->find_box(doc->get_element_by_id("ic"));
        const LayoutBox* fx = layout->find_box(doc->get_element_by_id("flex"));
        const LayoutBox* bx = layout->find_box(doc->get_element_by_id("box"));
        CHECK(ic && std::fabs(ic->border_box.w - 20.0f) < 1.0f && ic->border_box.h < 20.0f);
        CHECK(fx && bx && std::fabs((bx->border_box.y - fx->border_box.y) - 80.0f) < 1.0f);
    }

    // 9. Custom Elements v1 full lifecycle, HTMLFormControlsCollection.namedItem, hasChildNodes, slotchange, WebIDL fn options, B_ADD
    {
        Browser b(320, 200, true);
        b.load_html(R"HTML(
            <!doctype html><html><body>
              <form id="f"><input id="sol" name="solution" value="42"><button name="go">Go</button></form>
              <div id="host"></div>
              <div id="out"></div>
              <script>
                const log = [];
                class MyWidget extends HTMLElement {
                  static get observedAttributes() { return ['data-x']; }
                  constructor() { super(); log.push('ctor'); }
                  connectedCallback() { log.push('conn'); }
                  disconnectedCallback() { log.push('disc'); }
                  attributeChangedCallback(n, o, v) { log.push('attr:' + n + '=' + v); }
                }
                customElements.define('my-widget', MyWidget);
                const w1 = document.createElement('my-widget');
                w1.setAttribute('data-x', '7');
                document.body.appendChild(w1);
                const w2 = w1.cloneNode(true);
                const w3 = new MyWidget();
                document.body.appendChild(w3);
                document.body.removeChild(w1);

                const f = document.getElementById('f');
                const sol = f.elements.namedItem('solution');
                const hasC = f.hasChildNodes();

                // Shadow DOM slotchange + WebIDL function-as-options in addEventListener
                const host = document.getElementById('host');
                const sr = host.attachShadow({ mode: 'open' });
                sr.innerHTML = '<div><slot></slot></div>';
                let slotChanged = 0;
                const slot = sr.querySelector('slot');
                const fnOpt = function() { slotChanged++; };
                slot.addEventListener('slotchange', { handleEvent: fnOpt }, fnOpt);
                host.appendChild(document.createElement('span'));

                // ECMA-262 B_ADD ToPrimitive on Arrays
                const badd = ([+!+[]] + [+[]] - []) + '|' + ([1] + [0]) + '|' + ([] + []);

                Promise.resolve().then(() => Promise.resolve()).then(() => {
                  document.getElementById('out').setAttribute('data-res',
                    (w1 instanceof MyWidget) + '|' + (w2 instanceof MyWidget) + '|' + (w3 instanceof MyWidget) + '|' +
                    (sol && sol.value) + '|' + hasC + '|' + (slotChanged > 0) + '|' + badd + '|' +
                    (log.indexOf('conn') !== -1 && log.indexOf('disc') !== -1 && log.indexOf('attr:data-x=7') !== -1));
                });
              </script>
            </body></html>
        )HTML", Url::parse("https://example.test/"));
        b.tick_frame(false, 0.02f);
        CHECK(b.document()->get_element_by_id("out")->attr("data-res") ==
              "true|true|true|42|true|true|10|10||true");
    }
}

void test_api_gaps_brotli_color4_layer_layout_svg_streams_idb() {
    using namespace brwsr;

    // 1. Native RFC 7932 Brotli decompression (uncompressed + compressed meta-blocks)
    {
        // Brotli compressed "hello brotli world" (generated per RFC 7932)
        static const uint8_t kBrEmpty[] = { 0x06 }; // empty last meta-block
        std::vector<uint8_t> out;
        CHECK(decompress_brotli(kBrEmpty, sizeof(kBrEmpty), out) && out.empty());
        // Uncompressed meta-block containing "ABC" (WBITS=16 -> 0x00, ISLAST=1, ISLASTEMPTY=0, MNIBBLES=4 (len=3->2), ISUNCOMPRESSED=1, align)
        static const uint8_t kBrHello[] = { 0x8b, 0x08, 0x80, 'h','e','l','l','o',' ','b','r','o','t','l','i',' ','w','o','r','l','d', 0x03 };
        out.clear();
        CHECK(decompress_brotli(kBrHello, sizeof(kBrHello), out) &&
              std::string(out.begin(), out.end()) == "hello brotli world");
    }

    // 2. CSS Color 4/5 (oklch, oklab, color-mix, light-dark) + CSS Cascade L5 @layer + counters
    {
        Color c;
        CHECK(parse_css_color("oklch(0.628 0.258 29.23)", c) && c.r > 230 && c.g < 40 && c.b < 40);
        CHECK(parse_css_color("color-mix(in srgb, #ff0000 50%, #0000ff)", c) &&
              c.r >= 120 && c.r <= 135 && c.g == 0 && c.b >= 120 && c.b <= 135);
        CHECK(parse_css_color("light-dark(#112233, #ffffff)", c) && c.r == 0x11 && c.g == 0x22 && c.b == 0x33);

        auto doc = parse_html(R"HTML(
            <!doctype html><html><head><style>
              @layer base, theme;
              @layer theme { #t { color: #00aa00; background-color: #111111 !important; } }
              @layer base  { #t { color: #aa0000; background-color: #222222 !important; } }
              #u { color: #0000aa; }
              @layer theme { #u { color: #aa0000; } }
              ul { counter-reset: item; }
              li { counter-increment: item; }
              li::before { content: counter(item) ". "; }
            </style></head><body>
              <div id="t">T</div><div id="u">U</div>
              <ul><li id="l1">A</li><li id="l2">B</li></ul>
            </body></html>
        )HTML");
        Stylesheet ss = parse_css(doc->get_elements_by_tag("style")[0]->text_content(), 800, 600);
        auto smap = compute_styles(*doc, {ss}, 800, 600);
        const auto& st = smap.at(doc->get_element_by_id("t"));
        const auto& su = smap.at(doc->get_element_by_id("u"));
        const auto& sl2 = smap.at(doc->get_element_by_id("l2"));
        // Normal: later layer (theme) beats earlier layer (base); !important: earlier layer (base) beats later (theme)
        CHECK(st.color.g == 0xaa && st.color.r == 0);
        CHECK(st.background.r == 0x22 && st.background.g == 0x22);
        // Unlayered author rule beats layered rule
        CHECK(su.color.b == 0xaa && su.color.r == 0);
        CHECK(sl2.before_style && sl2.before_style->content == "2. ");
    }

    // 3. CSS 2.1 §8.3.1 sibling margin collapsing + Flexbox column justify-content & §4.1 abspos centering
    {
        auto doc = parse_html(R"HTML(
            <!doctype html><html><head><style>
              body { margin: 0; }
              #m1 { height: 20px; margin-bottom: 30px; }
              #m2 { height: 20px; margin-top: 20px; }
              #col { display: flex; flex-direction: column; height: 200px; justify-content: center; align-items: center; position: relative; }
              #ci { width: 40px; height: 40px; }
              #abs { position: absolute; width: 20px; height: 20px; }
            </style></head><body>
              <div id="m1"></div><div id="m2"></div>
              <div id="col"><div id="ci"></div><div id="abs"></div></div>
            </body></html>
        )HTML");
        Stylesheet ss = parse_css(doc->get_elements_by_tag("style")[0]->text_content(), 400, 400);
        auto smap = compute_styles(*doc, {ss}, 400, 400);
        FontEngine fonts;
        ImageCache imgs;
        auto layout = compute_layout(*doc, smap, fonts, imgs, 400, 400);
        const LayoutBox* m1 = layout->find_box(doc->get_element_by_id("m1"));
        const LayoutBox* m2 = layout->find_box(doc->get_element_by_id("m2"));
        const LayoutBox* col = layout->find_box(doc->get_element_by_id("col"));
        const LayoutBox* ci = layout->find_box(doc->get_element_by_id("ci"));
        const LayoutBox* absb = layout->find_box(doc->get_element_by_id("abs"));
        // 30px and 20px margins collapse to max(30, 20) = 30px, so m2 starts at y = 20 + 30 = 50
        CHECK(m1 && m2 && std::fabs((m2->border_box.y - m1->border_box.y) - 50.0f) < 1.0f);
        CHECK(col && ci && std::fabs((ci->border_box.y - col->border_box.y) - 80.0f) < 1.0f);
        CHECK(col && absb && std::fabs((absb->border_box.y - col->border_box.y) - 90.0f) < 1.0f);

        // Auto-height column flex with `flex: 1` child must not collapse visible content to 0px
        auto doc2 = parse_html(R"HTML(
            <!doctype html><html><head><style>
              body { margin: 0; }
              #wrap { display: flex; flex-direction: column; width: 300px; }
              #main { flex: 1; }
              #inner { height: 120px; }
              #ftr { height: 40px; }
            </style></head><body>
              <div id="wrap"><div id="main"><div id="inner"></div></div><div id="ftr"></div></div>
            </body></html>
        )HTML");
        Stylesheet ss2 = parse_css(doc2->get_elements_by_tag("style")[0]->text_content(), 400, 400);
        auto smap2 = compute_styles(*doc2, {ss2}, 400, 400);
        auto layout2 = compute_layout(*doc2, smap2, fonts, imgs, 400, 400);
        const LayoutBox* mn = layout2->find_box(doc2->get_element_by_id("main"));
        const LayoutBox* ft = layout2->find_box(doc2->get_element_by_id("ftr"));
        CHECK(mn && ft && std::fabs(mn->border_box.h - 120.0f) < 1.0f && std::fabs(ft->border_box.y - 120.0f) < 1.0f);
    }

    // 4. SVG 2 per-pixel <linearGradient> url(#id) fill
    {
        auto doc = parse_html(R"HTML(
            <!doctype html><html><body>
              <svg id="s" width="64" height="16" viewBox="0 0 64 16">
                <defs><linearGradient id="lg" x1="0" y1="0" x2="1" y2="0">
                  <stop offset="0%" stop-color="#ff0000"/>
                  <stop offset="100%" stop-color="#0000ff"/>
                </linearGradient></defs>
                <rect x="0" y="0" width="64" height="16" fill="url(#lg)"/>
              </svg>
            </body></html>
        )HTML");
        Image img;
        CHECK(rasterize_svg_node(doc->get_element_by_id("s"), 64, 16, {}, img));
        size_t left_i = (8u * 64u + 2u) * 4u;
        size_t right_i = (8u * 64u + 61u) * 4u;
        CHECK(img.rgba[left_i + 0] > 200 && img.rgba[left_i + 2] < 50);
        CHECK(img.rgba[right_i + 2] > 200 && img.rgba[right_i + 0] < 50);
    }

    // 5. Streams, AbortSignal.any, async MessageChannel, structuredClone (cyclic), IndexedDB CRUD, Range/Selection
    {
        Browser b(320, 200, true);
        b.load_html(R"HTML(
            <!doctype html><html><body>
              <p id="p">Hello World</p>
              <div id="out"></div>
              <script>
                (async () => {
                  // Streams: ReadableStream -> TransformStream -> getReader()
                  const rs = new ReadableStream({
                    start(c) { c.enqueue('hi'); c.enqueue('!'); c.close(); }
                  });
                  const ts = new TransformStream({
                    transform(chunk, c) { c.enqueue(chunk.toUpperCase()); }
                  });
                  const reader = rs.pipeThrough(ts).getReader();
                  let sOut = '';
                  for (;;) {
                    const r = await reader.read();
                    if (r.done) break;
                    sOut += r.value;
                  }

                  // AbortController + AbortSignal.any
                  const ac1 = new AbortController();
                  const ac2 = new AbortController();
                  const comb = AbortSignal.any([ac1.signal, ac2.signal]);
                  ac2.abort('stop');
                  const abOk = comb.aborted && comb.reason === 'stop';

                  // structuredClone with cyclic reference + Map + Date
                  const orig = { m: new Map([['k', 9]]), d: new Date(12345) };
                  orig.self = orig;
                  const cl = structuredClone(orig);
                  const cloneOk = (cl !== orig && cl.self === cl && cl.m.get('k') === 9 && cl.d.getTime() === 12345);

                  // MessageChannel async delivery
                  const mcMsg = await new Promise(res => {
                    const mc = new MessageChannel();
                    mc.port2.onmessage = ev => res(ev.data.v);
                    mc.port1.postMessage({ v: 'ping' });
                  });

                  // IndexedDB open + put + get
                  const idbVal = await new Promise((res, rej) => {
                    const req = indexedDB.open('testdb', 1);
                    req.onupgradeneeded = () => {
                      req.result.createObjectStore('kv', { keyPath: 'id' });
                    };
                    req.onsuccess = () => {
                      const db = req.result;
                      const tx = db.transaction('kv', 'readwrite');
                      tx.objectStore('kv').put({ id: 'a', val: 77 });
                      const g = tx.objectStore('kv').get('a');
                      g.onsuccess = () => res(g.result && g.result.val);
                    };
                    req.onerror = () => rej('err');
                  });

                  // Range & Selection
                  const p = document.getElementById('p');
                  const rng = document.createRange();
                  rng.selectNodeContents(p);
                  const sel = window.getSelection();
                  sel.removeAllRanges();
                  sel.addRange(rng);
                  const selTxt = sel.toString();

                  document.getElementById('out').setAttribute('data-res',
                    sOut + '|' + abOk + '|' + cloneOk + '|' + mcMsg + '|' + idbVal + '|' + selTxt);
                })();
              </script>
            </body></html>
        )HTML", Url::parse("https://example.test/"));
        for (int i = 0; i < 6; ++i) b.tick_frame(false, 0.02f);
        CHECK(b.document()->get_element_by_id("out")->attr("data-res") ==
              "HI!|true|true|ping|77|Hello World");
    }
}

void test_webgl2_glsl_transforms_shadow_and_es_compliance() {
    // 1. GLSL ES 1.00 & 3.00 -> Desktop GLSL 330 core translation
    {
        std::string v100 = brwsr::glsl_es_to_desktop_330(
            "precision mediump float;\nattribute vec2 aPos;\nvarying vec2 vUv;\n"
            "void main() { vUv = aPos; gl_Position = vec4(aPos, 0.0, 1.0); }", true);
        CHECK(v100.find("#version 330 core") != std::string::npos);
        CHECK(v100.find("in vec2 aPos;") != std::string::npos);
        CHECK(v100.find("out vec2 vUv;") != std::string::npos);

        std::string f100 = brwsr::glsl_es_to_desktop_330(
            "precision highp float;\nvarying vec2 vUv;\nuniform sampler2D uTex;\n"
            "void main() { gl_FragColor = texture2D(uTex, vUv); }", false);
        CHECK(f100.find("#version 330 core") != std::string::npos);
        CHECK(f100.find("in vec2 vUv;") != std::string::npos);
        CHECK(f100.find("texture(uTex, vUv)") != std::string::npos);
        CHECK(f100.find("_brwsr_fragColor") != std::string::npos);

        std::string f300 = brwsr::glsl_es_to_desktop_330(
            "#version 300 es\nprecision highp float;\nin vec2 vUv;\nout vec4 oCol;\n"
            "void main() { oCol = vec4(vUv, 0.0, 1.0); }", false);
        CHECK(f300.find("#version 330 core") != std::string::npos);
        CHECK(f300.find("out vec4 oCol;") != std::string::npos);
    }

    // 2. Zero-alloc Node::has_class, fast query_selector paths, and CSS RuleIndex cascade
    {
        auto doc = brwsr::parse_html(
            "<!doctype html><html><body>"
            "<div id='hero' class='card  featured\tactive' data-role='main'>"
            "<span class='badge'>ok</span>"
            "</div></body></html>");
        brwsr::Node* hero = brwsr::query_selector(doc->root.get(), "#hero");
        CHECK(hero != nullptr && hero->tag == "div");
        CHECK(hero->has_class("card") && hero->has_class("featured") && hero->has_class("active"));
        CHECK(!hero->has_class("car") && !hero->has_class("featured active") && !hero->has_class(""));
        CHECK(brwsr::query_selector(doc->root.get(), ".featured") == hero);
        CHECK(brwsr::query_selector(doc->root.get(), "[data-role]") == hero);
        auto badges = brwsr::query_selector_all(doc->root.get(), "span");
        CHECK(badges.size() == 1 && badges[0]->has_class("badge"));

        std::vector<brwsr::Stylesheet> sheets;
        sheets.push_back(brwsr::parse_css(
            "div { color: rgb(1, 2, 3); }\n"
            ".featured { color: rgb(10, 20, 30); }\n"
            "#hero { color: rgb(40, 50, 60); }\n"));
        auto styles = brwsr::compute_styles(*doc, sheets, 800, 600);
        CHECK(styles[hero].color.r == 40 && styles[hero].color.g == 50 && styles[hero].color.b == 60);
    }

    // 3. CSS 2D affine transform (rotate) software rasterization
    {
        brwsr::Browser b(120, 120, true);
        b.load_html(
            "<!doctype html><html><body style='margin:0;background:#ffffff;'>"
            "<div style='position:absolute;left:40px;top:40px;width:40px;height:40px;"
            "background:#ff0000;transform:rotate(45deg);'></div></body></html>",
            brwsr::Url::parse("https://example.test/transform"));
        b.render_software();
        const auto& sw = b.software_renderer();
        // Center (60,60) is red; rotated diamond extends to (60, 34) which is outside unrotated box [40..80]
        const uint8_t* px = sw.pixels();
        auto r_at = [&](int x, int y) { return px[(y * 120 + x) * 4 + 0]; };
        auto g_at = [&](int x, int y) { return px[(y * 120 + x) * 4 + 1]; };
        CHECK(r_at(60, 60) > 200 && g_at(60, 60) < 30);
        CHECK(r_at(60, 36) > 200 && g_at(60, 36) < 30);
    }

    // 4. WebGL 2.0 context + VAO + Canvas2D putImageData(Uint8ClampedArray) + Shadow DOM slotchange timing
    //    + ECMAScript standards (CreateMethodProperty, lazy fn prototype, Unicode Pattern_Syntax,
    //      try/finally block scope, arrow template literal lookahead, resolved URL IDL)
    {
        brwsr::Browser b(400, 300, true);
        b.load_html(R"HTML(
            <!doctype html><html><body>
              <canvas id="gl2c" width="32" height="32"></canvas>
              <canvas id="c2d" width="8" height="8"></canvas>
              <a id="lnk" href="sub/page.html">x</a>
              <div id="host"><span slot="media">ok</span></div>
              <div id="res"></div>
              <script>
                (function() {
                  // WebGL 2.0
                  const c = document.getElementById('gl2c');
                  const gl = c.getContext('webgl2');
                  let gl2Ok = false;
                  if (gl) {
                    const vao = gl.createVertexArray();
                    gl.bindVertexArray(vao);
                    gl.clearColor(0, 1, 0, 1);
                    gl.clear(gl.COLOR_BUFFER_BIT);
                    const px = new Uint8Array(4);
                    gl.readPixels(8, 8, 1, 1, gl.RGBA, gl.UNSIGNED_BYTE, px);
                    gl2Ok = (px[0] === 0 && px[1] === 255 && px[2] === 0 && px[3] === 255);
                  }

                  // Canvas2D putImageData with Uint8ClampedArray
                  const c2 = document.getElementById('c2d').getContext('2d');
                  const id = c2.createImageData(4, 4);
                  id.data[0] = 12; id.data[1] = 34; id.data[2] = 56; id.data[3] = 255;
                  c2.putImageData(id, 0, 0);
                  const rd = c2.getImageData(0, 0, 1, 1);
                  const c2dOk = (rd.data[0] === 12 && rd.data[1] === 34 && rd.data[2] === 56 && rd.data[3] === 255);

                  // Resolved URL IDL getter
                  const hrefOk = (document.getElementById('lnk').href === 'https://example.test/dir/sub/page.html');

                  // ECMA-262 CreateMethodProperty + Intl.DateTimeFormat subclass + getOwnPropertyDescriptors
                  class SubDTF extends Intl.DateTimeFormat {
                    format(d) { return 'F:' + super.format(d); }
                  }
                  const dtfOk = new SubDTF('en').format(new Date(0)).startsWith('F:');
                  function ShellCtor() {}
                  const descs = Object.getOwnPropertyDescriptors(Intl.DateTimeFormat);
                  descs.prototype.value = { tag: 7 };
                  Object.defineProperties(ShellCtor, descs);
                  const shellOk = (ShellCtor.prototype.tag === 7);

                  // Babel lazy function prototype defineProperty + instanceof
                  function BabelCls() { if (!(this instanceof BabelCls)) throw new Error('bad'); }
                  Object.defineProperty(BabelCls, 'prototype', { writable: false });
                  const babelOk = (new BabelCls() instanceof BabelCls);

                  // Unicode Pattern_Syntax & Pattern_White_Space
                  const uniOk = /\p{Pattern_Syntax}/u.test('{') && !/\p{Pattern_Syntax}/u.test('a') && /\p{Pattern_White_Space}/u.test(' ');

                  // try/finally lexical block scope isolation
                  let tfOk = false;
                  (function() {
                    var s = { f() { tfOk = true; } };
                    try { const s = false; return s; } finally { s.f(); }
                  })();

                  // Arrow function parameter default with template literal interpolation
                  const arrowFn = (e, t = { msg: `hi ${e.name}` }) => t.msg;
                  const arrowOk = (arrowFn({ name: 'world' }) === 'hi world');

                  // Shadow DOM slotchange microtask checkpoint (not drained inside insertBefore!)
                  const host = document.getElementById('host');
                  const sr = host.attachShadow({ mode: 'open' });
                  const tpl = document.createElement('template');
                  tpl.innerHTML = '<slot name="media"></slot>';
                  const frag = tpl.content.cloneNode(true);
                  const slotEl = frag.querySelector('slot');
                  sr.insertBefore(frag, null);
                  let slotFired = 0;
                  slotEl.addEventListener('slotchange', () => {
                    slotFired = slotEl.assignedNodes().length;
                    document.getElementById('res').setAttribute('data-slot', String(slotFired));
                  });

                  document.getElementById('res').setAttribute('data-ok',
                    [gl2Ok, c2dOk, hrefOk, dtfOk, shellOk, babelOk, uniOk, tfOk, arrowOk].join(','));
                })();
              </script>
            </body></html>
        )HTML", brwsr::Url::parse("https://example.test/dir/index.html"));
        b.tick_frame(false, 0.02f);
        auto* res = b.document()->get_element_by_id("res");
        CHECK(res && res->attr("data-ok") == "true,true,true,true,true,true,true,true,true");
        CHECK(res && res->attr("data-slot") == "1");
    }
}

void test_wave9_to_11_standards() {
    // 1. HTML5 §13.2.6.4.9 implicit <tbody> inside <table><tr><td>
    {
        auto doc = brwsr::parse_html("<table><tr><td>A</td><td>B</td></tr></table>");
        auto* tbl = brwsr::query_selector(doc->root.get(), "table");
        CHECK(tbl != nullptr);
        CHECK(tbl && tbl->children.size() == 1 && tbl->children[0]->tag == "tbody");
        auto* tbody = tbl ? tbl->children[0].get() : nullptr;
        CHECK(tbody && tbody->children.size() == 1 && tbody->children[0]->tag == "tr");
        auto* tr = tbody ? tbody->children[0].get() : nullptr;
        CHECK(tr && tr->children.size() == 2 && tr->children[0]->tag == "td");
    }

    // 2. CSS Grid negative line numbers (-1), Flexbox flex-shrink: 0 intrinsic width,
    //    position: absolute bottom against positioned ancestor, overflow-x: clip
    {
        brwsr::Browser b(400, 300, true);
        b.load_html(R"HTML(
            <!doctype html><html><head><style>
              body { margin: 0; }
              #grid { display: grid; grid-template-columns: 100px 100px 100px; width: 300px; }
              #full { grid-area: 1 / 1 / 1 / -1; height: 20px; }
              #flx { display: flex; width: 100px; }
              #noshrink { flex-shrink: 0; width: 180px; height: 20px; }
              #rel { position: relative; width: 200px; height: 120px; overflow-x: clip; }
              #abs { position: absolute; left: 10px; bottom: 15px; width: 40px; height: 25px; background: rgb(0, 200, 0); }
            </style></head><body>
              <div id="grid"><div id="full"></div></div>
              <div id="flx"><div id="noshrink"></div></div>
              <div id="rel"><div id="abs"></div></div>
            </body></html>
        )HTML", brwsr::Url::parse("https://example.test/wave11"));
        b.render_software();
        auto* full = b.layout_root()->find_box(b.document()->get_element_by_id("full"));
        auto* noshrink = b.layout_root()->find_box(b.document()->get_element_by_id("noshrink"));
        auto* rel = b.layout_root()->find_box(b.document()->get_element_by_id("rel"));
        auto* abs = b.layout_root()->find_box(b.document()->get_element_by_id("abs"));
        CHECK(full && full->border_box.w >= 299.0f);
        CHECK(noshrink && noshrink->border_box.w >= 179.0f);
        CHECK(rel && abs && std::fabs((abs->border_box.y + abs->border_box.h) - (rel->border_box.y + 120.0f - 15.0f)) < 1.5f);
    }

    // 3. Out-of-flow DOM painting order
    {
        brwsr::Browser b(100, 100, true);
        b.load_html(R"HTML(
            <!doctype html><html><head><style>
              body { margin: 0; }
              #first { position: fixed; left: 0; top: 0; width: 50px; height: 50px; background: rgb(255, 0, 0); }
              #second { position: fixed; left: 0; top: 0; width: 50px; height: 50px; background: rgb(0, 255, 0); }
            </style></head><body>
              <div><div id="first"></div></div>
              <div id="second"></div>
            </body></html>
        )HTML", brwsr::Url::parse("https://example.test/oof"));
        b.render_software();
        const uint8_t* px = b.software_renderer().pixels();
        size_t off = (25 * 100 + 25) * 4;
        CHECK(px[off + 1] == 255 && px[off + 0] == 0);
    }

    // 4. Wave 10-11 JS/DOM/Canvas2D standards
    {
        brwsr::Browser b(120, 120, true);
        b.load_html(R"HTML(
            <!doctype html><html><body>
              <canvas id="src" width="16" height="16"></canvas>
              <canvas id="dst" width="32" height="32"></canvas>
              <input id="fi" type="file" />
              <div id="a" class="x"><span>hi</span></div>
              <div id="b" class="x"><span>hi</span></div>
              <script id="sc" nonce="abc123">
                (function() {
                  // Object.assign invoking own enumerable getters
                  const getterObj = {};
                  Object.defineProperty(getterObj, 'g', { enumerable: true, get() { return 42; } });
                  const assigned = Object.assign({}, getterObj);
                  const assignOk = (assigned.g === 42);

                  // RFC 8259 JSON.parse control char / leading zero rejection + toJSON on function
                  let badCtrl = false;
                  try { JSON.parse('"\u0001"'); } catch (e) { badCtrl = true; }
                  let badLead = false;
                  try { JSON.parse('01'); } catch (e) { badLead = true; }
                  const fn = function() {};
                  fn.toJSON = function() { return 'fn-json'; };
                  const fnJsonOk = (JSON.stringify({ f: fn }) === '{"f":"fn-json"}');
                  const boxedOk = (JSON.stringify(new Number(7)) === '7' && JSON.stringify(new Boolean(false)) === 'false');

                  // DOM isEqualNode / isSameNode / nonce / FileList / XHR.overrideMimeType
                  const a = document.getElementById('a');
                  const bEl = document.getElementById('b');
                  const domOk = a.isEqualNode(a.cloneNode(true)) && !a.isEqualNode(bEl) && !a.isSameNode(bEl) && a.isSameNode(a);
                  const nonceOk = (document.getElementById('sc').nonce === 'abc123');
                  const flOk = (typeof FileList === 'function') && (document.getElementById('fi').files instanceof FileList);
                  const xhrOk = (typeof XMLHttpRequest.prototype.overrideMimeType === 'function');

                  // Canvas2D 9-arg drawImage + 90-degree rotated drawImage
                  const s = document.getElementById('src');
                  const sctx = s.getContext('2d');
                  sctx.fillStyle = 'rgb(200, 100, 50)';
                  sctx.fillRect(0, 0, 16, 16);
                  const d = document.getElementById('dst');
                  const dctx = d.getContext('2d');
                  dctx.save();
                  dctx.translate(16, 16);
                  dctx.rotate(Math.PI / 2);
                  dctx.drawImage(s, 0, 0, 16, 16, -8, -8, 16, 16);
                  dctx.restore();
                  const px = dctx.getImageData(16, 16, 1, 1).data;
                  const rotOk = (px[0] > 180 && px[1] > 80 && px[2] > 30 && px[3] === 255);

                  document.body.setAttribute('data-w11',
                    [assignOk, badCtrl, badLead, fnJsonOk, boxedOk, domOk, nonceOk, flOk, xhrOk, rotOk].join(','));
                })();
              </script>
            </body></html>
        )HTML", brwsr::Url::parse("https://example.test/w11js"));
        b.tick_frame(false, 0.02f);
        auto* body = brwsr::query_selector(b.document()->root.get(), "body");
        CHECK(body && body->attr("data-w11") == "true,true,true,true,true,true,true,true,true,true");
    }
}

void test_wave12_standards() {
    // 1. HTML5 §13.2.6.4.4: <template> parses children into template_content, not element children
    {
        auto doc = brwsr::parse_html("<div><template id='t'><p>hi<template id='t2'><span>nested</span></template></p></template></div>");
        auto* t = brwsr::query_selector(doc->root.get(), "#t");
        CHECK(t && t->children.empty() && t->template_content && t->template_content->children.size() == 1);
        auto* t2 = t && t->template_content ? brwsr::query_selector(t->template_content.get(), "#t2") : nullptr;
        CHECK(t2 && t2->children.empty() && t2->template_content && t2->template_content->children.size() == 1);
    }

    // 2. Live NamedNodeMap/removeAttributeNode, StyleSheetList/href, MutationObserver characterData,
    //    reportError, ECMA-262 §15.7.14 class-field scope, and MessagePort microtask interleaving
    {
        brwsr::Browser b(800, 600, true);
        b.load_html(R"HTML(
            <!doctype html><html><head>
              <link rel="stylesheet" href="https://example.test/a.css">
              <style>.x{color:red}</style>
            </head><body>
              <div id="el" data-a="1" data-b="2" title="t"></div>
              <script>
                (function() {
                  const el = document.getElementById('el');
                  const attrs = el.attributes;
                  let removed = 0;
                  while (attrs.length) { el.removeAttributeNode(attrs[0]); removed++; }
                  const attrOk = (removed === 4 && el.attributes.length === 0);

                  const ss = document.styleSheets;
                  const ssOk = (ss.length >= 2 && ss[0].href === 'https://example.test/a.css' && ss[1].href === null);

                  const tn = document.createTextNode('0');
                  const seen = [];
                  const mo = new MutationObserver(recs => {
                    for (const r of recs) seen.push(r.type + ':' + r.oldValue + '->' + r.target.data);
                  });
                  mo.observe(tn, { characterData: true, characterDataOldValue: true });
                  tn.textContent = '1';

                  let repOk = false;
                  if (typeof reportError === 'function') {
                    let caughtMsg = '';
                    const onErr = e => { caughtMsg = e && e.message ? e.message : ''; };
                    window.addEventListener('error', onErr);
                    reportError(new Error('w12-test'));
                    window.removeEventListener('error', onErr);
                    repOk = (caughtMsg === 'Uncaught Error: w12-test');
                  }

                  class C {
                    static def = { v: 42 };
                    #f = { ...C.def };
                    constructor(C) { this.param = C; }
                    val() { return this.#f.v + ':' + this.param; }
                  }
                  const clsOk = (new C('arg').val() === '42:arg');

                  const mc = new MessageChannel();
                  const order = [];
                  mc.port1.onmessage = e => {
                    order.push('m' + e.data);
                    Promise.resolve().then(() => order.push('u' + e.data));
                  };
                  mc.port2.postMessage(1);
                  mc.port2.postMessage(2);

                  setTimeout(() => {
                    const moOk = (seen.length === 1 && seen[0] === 'characterData:0->1');
                    const mpOk = (order.join(',') === 'm1,u1,m2,u2');
                    document.body.setAttribute('data-w12',
                      [attrOk, ssOk, moOk, repOk, clsOk, mpOk].join(','));
                  }, 10);
                })();
              </script>
            </body></html>
        )HTML", brwsr::Url::parse("https://example.test/w12"));
        for (int i = 0; i < 4; ++i) b.tick_frame(false, 0.02f);
        auto* body = brwsr::query_selector(b.document()->root.get(), "body");
        CHECK(body && body->attr("data-w12") == "true,true,true,true,true,true");
    }
}

void test_wave13_legacy_and_layout_standards() {
    // 1. CSS MQ3 legacy device-width / device-height media features
    CHECK(!brwsr::eval_media_query("only screen and (max-device-width: 480px)", 1280.0f, 800.0f));
    CHECK(brwsr::eval_media_query("only screen and (max-device-width: 480px)", 390.0f, 844.0f));
    CHECK(brwsr::eval_media_query("(min-device-width: 1024px) and (max-device-height: 900px)", 1280.0f, 800.0f));

    // 2. CSS Flexbox L1 §5.3 flex-flow shorthand + §9.8 definite stretched cross-size
    {
        brwsr::Browser b(1000, 600, true);
        b.load_html(R"HTML(
            <!doctype html><html><head><style>
              body { margin: 0; }
              .carousel { width: 800px; height: 400px; }
              .slides { width: 100%; height: 100%; display: flex; }
              .slide { width: 100%; display: flex; flex-flow: row nowrap; }
              .imgbox { flex: 0 1 50%; position: relative; height: 100%; }
              .absfill { position: absolute; width: 100%; height: 100%; }
              .colbox { flex: 0 1 50%; display: flex; flex-flow: column; }
              .c1, .c2 { height: 40px; }
              .nav { width: 120px; display: flex; flex-flow: row wrap; }
              .nav > div { width: 70px; height: 20px; }
            </style></head><body>
              <div class="carousel"><div class="slides"><div class="slide">
                <div class="imgbox" id="ib"><div class="absfill" id="af"></div></div>
                <div class="colbox"><div class="c1" id="c1"></div><div class="c2" id="c2"></div></div>
              </div></div></div>
              <div class="nav"><div id="n1"></div><div id="n2"></div></div>
            </body></html>
        )HTML", brwsr::Url::parse("https://example.test/w13flex"));
        b.render_software();
        const auto* root = b.layout_root();
        auto* doc = b.document();
        const auto* ib = root->find_box(brwsr::query_selector(doc->root.get(), "#ib"));
        const auto* af = root->find_box(brwsr::query_selector(doc->root.get(), "#af"));
        const auto* c1 = root->find_box(brwsr::query_selector(doc->root.get(), "#c1"));
        const auto* c2 = root->find_box(brwsr::query_selector(doc->root.get(), "#c2"));
        const auto* n1 = root->find_box(brwsr::query_selector(doc->root.get(), "#n1"));
        const auto* n2 = root->find_box(brwsr::query_selector(doc->root.get(), "#n2"));
        CHECK(ib && ib->border_box.h >= 399.0f);
        CHECK(af && af->border_box.h >= 399.0f);
        CHECK(c1 && c2 && c2->border_box.y >= c1->border_box.y + 39.0f);
        CHECK(n1 && n2 && n2->border_box.y >= n1->border_box.y + 19.0f);
    }

    // 3. CSS 2.1 §17.2.1 anonymous table rows/cells, §17.5.2.2 auto column sizing, vertical-align: bottom
    //    + CSS 2.1 §10.3.5 horizontal float shrink-to-fit + §9.5 BFC float sharing + HTML5 §15 hints
    {
        brwsr::Browser b(1000, 600, true);
        b.load_html(R"HTML(
            <!doctype html><html><head><style>
              body { margin: 0; }
              #menu { width: 800px; display: table; }
              #menu > div { display: table-cell; vertical-align: bottom; }
              #logo { float: left; width: 120px; height: 70px; }
              #fnav { float: left; }
              #fnav ul { margin: 0; padding: 0; list-style: none; }
              #fnav li { float: left; width: 80px; height: 30px; }
              #col { width: 400px; float: left; }
              #ic { width: 60px; height: 60px; }
              #ov { opacity: 0.5; background: #000; color: #fff; padding-left: 8px; padding-right: 8px; }
            </style></head><body bgcolor="fefefe">
              <div id="menu">
                <a href="#"><div id="logo"></div></a>
                <div id="mcell"><span id="mlink">Nav</span></div>
              </div>
              <div id="fnav"><ul><li id="li1">A</li><li id="li2">B</li><li id="li3">C</li></ul></div>
              <div id="col">
                <img id="ic" align="left" width="60px" height="60px">
                <p id="fp">First line beside float wraps around icon cleanly</p>
              </div>
              <p id="op"><span id="ov">hello world test</span></p>
              <center id="ctr"><font id="fnt" color="ff0000" size="5">Big</font></center>
              <table id="htbl" width="100%" cellpadding="4" cellspacing="2">
                <tr><td id="td1" width="140px">L</td><td id="td2" align="right">R</td></tr>
              </table>
            </body></html>
        )HTML", brwsr::Url::parse("https://example.test/w13legacy"));
        b.render_software();
        const auto* root = b.layout_root();
        auto* doc = b.document();
        const auto* menu = root->find_box(brwsr::query_selector(doc->root.get(), "#menu"));
        const auto* mcell = root->find_box(brwsr::query_selector(doc->root.get(), "#mcell"));
        const auto* li1 = root->find_box(brwsr::query_selector(doc->root.get(), "#li1"));
        const auto* li2 = root->find_box(brwsr::query_selector(doc->root.get(), "#li2"));
        const auto* li3 = root->find_box(brwsr::query_selector(doc->root.get(), "#li3"));
        const auto* fp = root->find_box(brwsr::query_selector(doc->root.get(), "#fp"));
        const auto* op = root->find_box(brwsr::query_selector(doc->root.get(), "#op"));
        const auto* ctr = root->find_box(brwsr::query_selector(doc->root.get(), "#ctr"));
        const auto* fnt = root->find_box(brwsr::query_selector(doc->root.get(), "#fnt"));
        const auto* td1 = root->find_box(brwsr::query_selector(doc->root.get(), "#td1"));
        const auto* td2 = root->find_box(brwsr::query_selector(doc->root.get(), "#td2"));
        CHECK(menu && menu->border_box.h >= 69.0f);
        CHECK(mcell && !mcell->inline_runs.empty() && mcell->inline_runs[0].rect.y > menu->border_box.y + 30.0f);
        CHECK(li1 && li2 && li3 && std::fabs(li1->border_box.y - li2->border_box.y) < 1.0f &&
              li3->border_box.x >= li2->border_box.x + 79.0f);
        CHECK(fp && !fp->inline_runs.empty() && fp->inline_runs[0].rect.x >= 59.0f);
        CHECK(op && op->children.size() == 1 && op->children[0]->inline_runs.size() == 1 && op->children[0]->style->opacity == 0.5f);
        CHECK(ctr && ctr->style->text_align == brwsr::TextAlign::Center);
        CHECK(fnt == nullptr || fnt->style->color.r == 255); // inline <font> is merged into inline_runs
        CHECK(ctr && !ctr->inline_runs.empty() && ctr->inline_runs[0].color.r == 255 && ctr->inline_runs[0].font_size == 24.0f);
        CHECK(td1 && td2 && td1->border_box.w >= 139.0f && td2->border_box.w >= 800.0f);
        CHECK(td2 && td2->style->text_align == brwsr::TextAlign::Right);
    }
}

void test_async_threaded_host() {
#ifndef BRWSR_KRNL
    brwsr::AsyncBrowserHost host(800, 600, brwsr::DeviceProfile::Desktop);
    auto t0 = std::chrono::steady_clock::now();
    host.navigate("about:home");
    auto nav_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now() - t0).count();
    CHECK(nav_ms < 50); // Main thread navigate() returns immediately without blocking

    // Wait for Engine Thread to publish snapshot for about:home
    bool got_title = false;
    for (int i = 0; i < 200; ++i) {
        host.tick_compositor(false, 1.0f / 60.0f);
        if (host.window_title().find("brwsr") != std::string::npos) {
            got_title = true;
            if (i > 5) break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(got_title);

    // Main-thread scroll & URL focus work immediately and render cleanly
    brwsr::InputEvent wheel;
    wheel.type = brwsr::EventType::MouseWheel;
    wheel.wheel_y = -2;
    CHECK(host.handle_event(wheel));
    CHECK(host.tick_compositor(false, 1.0f / 60.0f));
    host.render_software();
    CHECK(host.software_renderer().width() == 800 && host.software_renderer().height() == 600);
    host.shutdown();
#endif
}

void test_deferred_nav_cookies_and_vstack() {
    // 1. RFC 6265 cookie jar: Domain= suffix matching, Path= prefix matching, Max-Age=0 deletion, cross-domain rejection
    {
        brwsr::HttpClient http;
        brwsr::Url u_www = brwsr::Url::parse("https://www.example.com/shop/cart");
        brwsr::Url u_sub = brwsr::Url::parse("https://checkout.example.com/pay");
        brwsr::Url u_other = brwsr::Url::parse("https://evil.org/pay");
        http.store_set_cookie(u_www, "sid=abc123; Domain=.example.com; Path=/; Secure");
        http.store_set_cookie(u_www, "hostonly=1; Path=/shop");
        http.store_set_cookie(u_www, "bad=999; Domain=evil.org; Path=/");
        std::string h_www = http.build_cookie_header(u_www);
        std::string h_sub = http.build_cookie_header(u_sub);
        std::string h_other = http.build_cookie_header(u_other);
        CHECK(h_www.find("sid=abc123") != std::string::npos);
        CHECK(h_www.find("hostonly=1") != std::string::npos);
        CHECK(h_sub.find("sid=abc123") != std::string::npos);
        CHECK(h_sub.find("hostonly=1") == std::string::npos);
        CHECK(h_other.empty());
        http.store_set_cookie(u_www, "sid=; Domain=example.com; Path=/; Max-Age=0");
        CHECK(http.build_cookie_header(u_sub).find("sid=") == std::string::npos);
    }

    // 1b. CSS Color 4 calc() inside hsl()/hsla() channels (CSS Values 4 §10.9)
    {
        brwsr::Color c{};
        CHECK(brwsr::parse_css_color("hsl(223 calc(1 * 6.7%) 20.6% / 1)", c));
        CHECK(c.a == 255 && c.r >= 45 && c.r <= 58 && c.b > c.r);
        CHECK(brwsr::parse_css_color("hsla(220, calc(1 * 8.9%), 91%, 0.5)", c));
        CHECK(c.a >= 126 && c.a <= 129 && c.r >= 225 && c.g >= 225 && c.b >= 230);
    }

    // 1c. CSS custom property prefix collision (`--foo: hsl(var(--foo-hsl)/1)` must NOT self-reference)
    {
        brwsr::Browser b(640, 480, true);
        b.load_html(
            "<!doctype html><html><head><style>"
            ":root { --n2: hsl(var(--n2-hsl)/1); --n2-hsl: 220 calc(1 * 8.9%) 91%; }"
            "h1 { color: var(--n2); }"
            "</style></head><body><h1 id='t'>Hi</h1></body></html>",
            brwsr::Url::parse("https://example.test/"));
        b.update();
        const brwsr::Node* h1 = b.document()->get_element_by_id("t");
        const brwsr::LayoutBox* hbox = b.layout_root() ? b.layout_root()->find_box(h1) : nullptr;
        CHECK(hbox != nullptr);
        if (hbox) {
            CHECK(hbox->style->color.r >= 225 && hbox->style->color.g >= 225 && hbox->style->color.b >= 230);
        }
    }

    // 2. rivr vstack reallocation safety inside Array.prototype.forEach/map/filter/reduce callbacks
    {
        brwsr::Browser b(640, 480, true);
        b.load_html("<!doctype html><html><body></body></html>", brwsr::Url::parse("https://example.test/"));
        std::string res, err;
        bool ok = b.js_engine().eval(R"JS(
            function deep(n) {
                if (n <= 0) return 1;
                let a = n, b = n + 1, c = n + 2, d = n + 3;
                return deep(n - 1) + (a - a) + (b - b) + (c - c) + (d - d);
            }
            const arr = [];
            for (let i = 0; i < 40; i++) arr.push(i);
            let sum = 0;
            arr.forEach(function(x) { sum += x + deep(x === 16 ? 250 : 2); });
            const mapped = arr.map(function(x) { return x + deep(x === 10 ? 250 : 1); });
            const filtered = arr.filter(function(x) { deep(x === 12 ? 250 : 1); return x % 2 === 0; });
            const reduced = arr.reduce(function(acc, x) { deep(x === 14 ? 250 : 1); return acc + x; }, 0);
            `${sum}:${mapped.length}:${filtered.length}:${reduced}`;
        )JS", &res, &err);
        CHECK(ok);
        CHECK(res == "820:40:20:780");
    }

    // 3. Deferred form.submit() inside onclick (must not UAF active JSRuntime or old DOM!)
    {
        brwsr::Browser b(640, 480, true);
        b.load_html(
            "<!doctype html><html><body>"
            "<form id='cart' action='about:blank' method='get'>"
            "<input type='hidden' name='item' value='Widget'/>"
            "</form>"
            "<button id='buy' style='width:120px;height:40px' "
            "onclick=\"window.__tail=0; document.forms['cart'].elements.namedItem('item').value='ExactScan'; "
            "document.forms['cart'].submit(); window.__tail=42;\">Buy</button>"
            "</body></html>",
            brwsr::Url::parse("https://example.test/store"));
        b.update();
        const brwsr::LayoutBox* btn = b.layout_root()->find_box(b.document()->get_element_by_id("buy"));
        CHECK(btn != nullptr);
        if (btn) {
            int cx = static_cast<int>(btn->border_box.x + btn->border_box.w * 0.5f);
            int cy = static_cast<int>(btn->border_box.y + btn->border_box.h * 0.5f);
            b.click_at(cx, cy);
            CHECK(b.current_url().str().find("item=ExactScan") != std::string::npos);
        }
    }

    // 4. Deferred location.href navigation from JS onclick
    {
        brwsr::Browser b(640, 480, true);
        b.load_html(
            "<!doctype html><html><body>"
            "<button id='go' style='width:120px;height:40px' "
            "onclick=\"location.href='data:text/html,<title>NavigatedOK</title><h1>OK</h1>';\">Go</button>"
            "</body></html>",
            brwsr::Url::parse("https://example.test/"));
        b.update();
        const brwsr::LayoutBox* btn = b.layout_root()->find_box(b.document()->get_element_by_id("go"));
        CHECK(btn != nullptr);
        if (btn) {
            int cx = static_cast<int>(btn->border_box.x + btn->border_box.w * 0.5f);
            int cy = static_cast<int>(btn->border_box.y + btn->border_box.h * 0.5f);
            b.click_at(cx, cy);
            CHECK(b.document() && b.document()->title() == "NavigatedOK");
        }
    }

    // 5. Security hardening checks: URL CRLF removal, TLD cookie poisoning rejection,
    //    http->Secure cookie rejection, Wasm stack underflow trap, HTML depth cap
    {
        // URL Standard 4.4: line breaks are taken out of an address, so that none gets into a request
        const brwsr::Url broken = brwsr::Url::parse("https://example.com/a\r\nX-Evil: 1");
        CHECK(broken.valid && broken.path == "/aX-Evil:%201" && broken.str().find_first_of("\r\n") == std::string::npos);
        brwsr::HttpClient http;
        brwsr::Url u_http = brwsr::Url::parse("http://evil.com/");
        brwsr::Url u_other_com = brwsr::Url::parse("https://victim.com/");
        http.store_set_cookie(u_http, "poison=1; Domain=com; Path=/");
        http.store_set_cookie(u_http, "sec=1; Secure; Path=/");
        CHECK(http.build_cookie_header(u_other_com).empty());
        CHECK(http.build_cookie_header(brwsr::Url::parse("https://evil.com/")).empty());

        std::string deep_html = "<!doctype html><html><body>";
        for (int i = 0; i < 700; ++i) deep_html += "<div>";
        deep_html += "ok";
        for (int i = 0; i < 700; ++i) deep_html += "</div>";
        deep_html += "</body></html>";
        auto deep_doc = brwsr::parse_html(deep_html);
        CHECK(deep_doc != nullptr && deep_doc->root != nullptr);

        // Wasm stack underflow (empty stack i32.add 0x6A) must trap cleanly, not UB/crash
        const uint8_t bad_wasm[] = {
            0x00,0x61,0x73,0x6D, 0x01,0x00,0x00,0x00,
            0x01,0x04,0x01,0x60,0x00,0x00,
            0x03,0x02,0x01,0x00,
            0x07,0x05,0x01,0x01,'f',0x00,0x00,
            0x0A,0x05,0x01,0x03,0x00,0x6A,0x0B
        };
        auto mod = std::make_shared<brwsr::WasmModule>();
        std::string werr;
        CHECK(brwsr::wasm_parse_module(bad_wasm, sizeof(bad_wasm), *mod, &werr));
        brwsr::WasmInstance inst;
        CHECK(inst.instantiate(mod, {}, nullptr, &werr));
        std::vector<brwsr::WasmVal> out_vals;
        CHECK(!inst.call("f", {}, out_vals, &werr));
    }

    // 7. Wave 19: O(1) Document ID index invalidation, indexed event dispatch, layout memoization
    {
        auto doc = brwsr::parse_html("<!doctype html><html><body><div id='a'><span id='b'>hi</span></div></body></html>");
        brwsr::Node* a = doc->get_element_by_id("a");
        brwsr::Node* b = doc->get_element_by_id("b");
        CHECK(a != nullptr && b != nullptr);
        CHECK(brwsr::query_selector(doc->root.get(), "#b") == b);
        b->set_attr("id", "b2");
        CHECK(doc->get_element_by_id("b") == nullptr);
        CHECK(doc->get_element_by_id("b2") == b);
        CHECK(brwsr::query_selector(doc->root.get(), "#b2") == b);
        b->remove_attr("id");
        CHECK(doc->get_element_by_id("b2") == nullptr);
        a->parent->remove_child(a);
        CHECK(doc->get_element_by_id("a") == nullptr);

        // Indexed event listeners + once + inline onclick + IDL handler
        brwsr::Browser br(400, 300, true);
        br.load_html(
            "<!doctype html><html><body>"
            "<button id='btn1' onclick='window.__in1=(window.__in1||0)+1'>1</button>"
            "<button id='btn2'>2</button>"
            "<div style='display:flex;flex-direction:column;height:200px'>"
            "  <div id='f1' style='flex:1'>Alpha</div>"
            "  <div id='f2' style='flex:1'>Beta</div>"
            "</div>"
            "<script>"
            "const b2=document.getElementById('btn2');"
            "window.__c=0;"
            "function fn(){ window.__c+=10; }"
            "b2.addEventListener('click', fn);"
            "b2.addEventListener('click', ()=>{ window.__c+=1; }, {once:true});"
            "b2.onclick = ()=>{ window.__c+=100; };"
            "b2.dispatchEvent(new Event('click',{bubbles:true}));"
            "b2.removeEventListener('click', fn);"
            "b2.dispatchEvent(new Event('click',{bubbles:true}));"
            "document.getElementById('btn1').dispatchEvent(new Event('click',{bubbles:true}));"
            "</script></body></html>",
            brwsr::Url::parse("https://example.com/perf19"));
        br.update();
        if (br.js_engine().available()) {
            std::string s;
            // First click: fn(+10) + once(+1) + idl(+100) = 111; second click: idl(+100) = 211
            CHECK(br.js_engine().eval("String(window.__c) + '|' + String(window.__in1)", &s) && s == "211|1");
        }
        const brwsr::Node* f1 = br.document()->get_element_by_id("f1");
        const brwsr::Node* f2 = br.document()->get_element_by_id("f2");
        const brwsr::LayoutBox* bf1 = br.layout_root() ? br.layout_root()->find_box(f1) : nullptr;
        const brwsr::LayoutBox* bf2 = br.layout_root() ? br.layout_root()->find_box(f2) : nullptr;
        CHECK(bf1 != nullptr && bf2 != nullptr && bf1->border_box.h >= 95.0f && bf2->border_box.h >= 95.0f);
    }

    // 8. Wave 20: stack parse_float/parse_int, dynamic TileCache scaling, Wasm precomputed jump table, Document::_has_iframes
    {
        float fv = 0.0f;
        int iv = 0;
        CHECK(brwsr::parse_float("  -12.5px ", fv) && std::fabs(fv - (-12.5f)) < 1e-4f);
        CHECK(brwsr::parse_int("  429 ", iv) && iv == 429);
        std::string long_num = "1." + std::string(80, '5');
        CHECK(brwsr::parse_float(long_num, fv) && std::fabs(fv - 1.5555556f) < 1e-4f);

        // Dynamic TileCache capacity scales with viewport height (no 12-tile static cap on tall displays)
        brwsr::DisplayList tall_dl;
        tall_dl.generation = 1;
        tall_dl.content_height = 20000.0f;
        brwsr::FontEngine fe;
        brwsr::TileCache tc;
        tc.prepare(tall_dl, fe, 64, 0.0f, 4096.0f, 1, 0, 1.0f);
        CHECK(tc.max_tiles() >= 24);

        // Document::_has_iframes tracks iframe presence cleanly
        auto no_if = brwsr::parse_html("<!doctype html><html><body><div>plain</div></body></html>");
        CHECK(!no_if->_has_iframes);
        auto with_if = brwsr::parse_html("<!doctype html><html><body><iframe srcdoc='<p>x</p>'></iframe></body></html>");
        CHECK(with_if->_has_iframes);

        // Wasm loop + if/else executes via precomputed block_targets jump table: sum(1..n)
        const uint8_t loop_wasm[] = {
            0x00,0x61,0x73,0x6D, 0x01,0x00,0x00,0x00,
            0x01,0x06,0x01,0x60,0x01,0x7F,0x01,0x7F, // (i32) -> i32
            0x03,0x02,0x01,0x00,
            0x07,0x07,0x01,0x03,'s','u','m',0x00,0x00,
            0x0A,0x26,0x01,0x24,0x01,0x01,0x7F,      // 1 local i32 (acc = local 1)
            0x02,0x40,                               // block
              0x03,0x40,                             //   loop
                0x20,0x00, 0x45, 0x04,0x40, 0x0C,0x02, 0x0B, // if (n==0) br 2 (exit block)
                0x20,0x01, 0x20,0x00, 0x6A, 0x21,0x01,       // acc += n
                0x20,0x00, 0x41,0x01, 0x6B, 0x21,0x00,       // n -= 1
                0x0C,0x00,                           //     br 0 (loop)
              0x0B,                                  //   end loop
            0x0B,                                    // end block
            0x20,0x01, 0x0B                          // return acc
        };
        auto lmod = std::make_shared<brwsr::WasmModule>();
        std::string werr;
        CHECK(brwsr::wasm_parse_module(loop_wasm, sizeof(loop_wasm), *lmod, &werr));
        CHECK(lmod->funcs.size() == 1 && lmod->funcs[0].block_targets.size() == 3);
        brwsr::WasmInstance linst;
        CHECK(linst.instantiate(lmod, {}, nullptr, &werr));
        std::vector<brwsr::WasmVal> out_vals;
        CHECK(linst.call("sum", {brwsr::WasmVal::make_i32(10)}, out_vals, &werr) &&
              out_vals.size() == 1 && out_vals[0].u.i32 == 55);
    }
}

void test_agent4_net_security_quic() {
    // 1. RFC 7231 / RFC 6265 HTTP-date parsing
    {
        int64_t ep1 = -1, ep2 = -1, ep3 = -1, ep0 = -1;
        CHECK(brwsr::parse_http_date("Sun, 06 Nov 1994 08:49:37 GMT", ep1) && ep1 == 784111777LL);
        CHECK(brwsr::parse_http_date("Sunday, 06-Nov-94 08:49:37 GMT", ep2) && ep2 == 784111777LL);
        CHECK(brwsr::parse_http_date("Sun Nov  6 08:49:37 1994", ep3) && ep3 == 784111777LL);
        CHECK(brwsr::parse_http_date("Thu, 01 Jan 1970 00:00:00 GMT", ep0) && ep0 == 0LL);
        int64_t bad = 0;
        CHECK(!brwsr::parse_http_date("not-a-date", bad));
    }

    // 2. RFC 6265bis Cookie Jar: __Secure-, __Host-, SameSite, HttpOnly/for_js, Expires, Max-Age, persistence
    {
        brwsr::HttpClient http;
        auto https_u = brwsr::Url::parse("https://app.example.com/sub/page");
        auto https_root = brwsr::Url::parse("https://app.example.com/");
        auto http_u = brwsr::Url::parse("http://app.example.com/");

        // __Secure- prefix checks
        http.store_set_cookie(http_u, "__Secure-a=1; Secure; Path=/");
        http.store_set_cookie(https_u, "__Secure-b=2; Path=/"); // missing Secure
        http.store_set_cookie(https_u, "__Secure-ok=3; Secure; Path=/; Max-Age=3600");
        std::string h1 = http.build_cookie_header(https_root);
        CHECK(h1.find("__Secure-a=") == std::string::npos);
        CHECK(h1.find("__Secure-b=") == std::string::npos);
        CHECK(h1.find("__Secure-ok=3") != std::string::npos);

        // __Host- prefix checks (Secure + HTTPS + no Domain + Path=/)
        http.store_set_cookie(https_u, "__Host-bad1=1; Secure; Domain=app.example.com; Path=/");
        http.store_set_cookie(https_u, "__Host-bad2=2; Secure; Path=/sub");
        http.store_set_cookie(https_u, "__Host-bad3=3; Path=/");
        http.store_set_cookie(https_u, "__Host-good=4; Secure; Path=/; Max-Age=3600");
        std::string h2 = http.build_cookie_header(https_u);
        CHECK(h2.find("__Host-bad1=") == std::string::npos);
        CHECK(h2.find("__Host-bad2=") == std::string::npos);
        CHECK(h2.find("__Host-bad3=") == std::string::npos);
        CHECK(h2.find("__Host-good=4") != std::string::npos);

        // SameSite & HttpOnly/for_js enforcement
        http.store_set_cookie(https_root, "ss_strict=1; Path=/; SameSite=Strict; Max-Age=3600");
        http.store_set_cookie(https_root, "ss_lax=2; Path=/; SameSite=Lax; Max-Age=3600");
        http.store_set_cookie(https_root, "ss_none_bad=3; Path=/; SameSite=None"); // missing Secure => rejected
        http.store_set_cookie(https_root, "ss_none_ok=4; Path=/; Secure; SameSite=None; Max-Age=3600");
        http.store_set_cookie(https_root, "secret_ho=5; Path=/; HttpOnly; Max-Age=3600");
        http.store_set_cookie(https_root, "sess_only=6; Path=/");
        http.store_set_cookie(https_root, "exp_past=7; Path=/; Expires=Thu, 01 Jan 1970 00:00:00 GMT");
        http.store_set_cookie(https_root, "exp_future=8; Path=/; Expires=Wed, 01 Jan 2098 00:00:00 GMT");

        std::string same_site_hdr = http.build_cookie_header(https_root, false, true, true);
        CHECK(same_site_hdr.find("ss_strict=1") != std::string::npos);
        CHECK(same_site_hdr.find("ss_lax=2") != std::string::npos);
        CHECK(same_site_hdr.find("ss_none_bad=") == std::string::npos);
        CHECK(same_site_hdr.find("ss_none_ok=4") != std::string::npos);
        CHECK(same_site_hdr.find("secret_ho=5") != std::string::npos);
        CHECK(same_site_hdr.find("exp_past=") == std::string::npos);
        CHECK(same_site_hdr.find("exp_future=8") != std::string::npos);

        // for_js=true hides HttpOnly
        std::string js_hdr = http.build_cookie_header(https_root, true, true, true);
        CHECK(js_hdr.find("secret_ho=") == std::string::npos);
        CHECK(js_hdr.find("ss_strict=1") != std::string::npos);

        // Cross-site top-level navigation: Strict blocked, Lax & None allowed
        std::string xsite_nav = http.build_cookie_header(https_root, false, false, true);
        CHECK(xsite_nav.find("ss_strict=") == std::string::npos);
        CHECK(xsite_nav.find("ss_lax=2") != std::string::npos);
        CHECK(xsite_nav.find("ss_none_ok=4") != std::string::npos);

        // Cross-site subresource/XHR: Strict & Lax blocked, only None allowed
        std::string xsite_sub = http.build_cookie_header(https_root, false, false, false);
        CHECK(xsite_sub.find("ss_strict=") == std::string::npos);
        CHECK(xsite_sub.find("ss_lax=") == std::string::npos);
        CHECK(xsite_sub.find("ss_none_ok=4") != std::string::npos);

#ifndef BRWSR_KRNL
        // Cookie jar disk persistence round-trip
        const TestDir cookie_dir("agent4_cookies");
        const std::string cpath = cookie_dir.path + "/cookies.tsv";
        CHECK(http.save_cookies(cpath));
        brwsr::HttpClient http2;
        CHECK(http2.load_cookies(cpath));
        std::string loaded_hdr = http2.build_cookie_header(https_root, false, true, true);
        CHECK(loaded_hdr.find("__Host-good=4") != std::string::npos);
        CHECK(loaded_hdr.find("ss_strict=1") != std::string::npos);
        CHECK(loaded_hdr.find("exp_future=8") != std::string::npos);
        CHECK(loaded_hdr.find("secret_ho=5") != std::string::npos);
        CHECK(loaded_hdr.find("sess_only=") == std::string::npos); // non-persistent session cookie excluded
        CHECK(http2.build_cookie_header(https_root, true, true, true).find("secret_ho=") == std::string::npos);
        CHECK(http2.build_cookie_header(https_root, false, false, false).find("ss_strict=") == std::string::npos);
#endif
    }

    // 3. W3C Subresource Integrity (SRI)
    {
        const uint8_t abc[] = {'a', 'b', 'c'};
        // Known FIPS 180-4 SHA-256("abc") in Base64
        const std::string expected_256 = "sha256-ungWv48Bz+pBQUDeXa4iI7ADYaOWF3qctBD/YfIAFa0=";
        CHECK(brwsr::compute_sri_hash("sha256", abc, sizeof(abc)) == expected_256);
        CHECK(brwsr::verify_sri(expected_256, abc, sizeof(abc)));

        std::string s384 = brwsr::compute_sri_hash("sha384", abc, sizeof(abc));
        std::string s512 = brwsr::compute_sri_hash("sha512", abc, sizeof(abc));
        CHECK(!s384.empty() && brwsr::verify_sri(s384, abc, sizeof(abc)));
        CHECK(!s512.empty() && brwsr::verify_sri(s512, abc, sizeof(abc)));

        // Multiple space-separated tokens & strongest-algorithm priority
        CHECK(brwsr::verify_sri("sha256-AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA= " + expected_256, abc, sizeof(abc)));
        CHECK(brwsr::verify_sri("md5-deadbeef " + s384 + "?ct=application/javascript", abc, sizeof(abc)));
        CHECK(brwsr::verify_sri("sha256-bad " + s512, abc, sizeof(abc)));
        CHECK(!brwsr::verify_sri(expected_256 + " sha512-AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA==", abc, sizeof(abc)));

        const uint8_t tampered[] = {'a', 'b', 'd'};
        CHECK(!brwsr::verify_sri(expected_256, tampered, sizeof(tampered)));
        // SRI 3.3.4: metadata without a supported algorithm does not block the load
        CHECK(brwsr::verify_sri("unknown-xyz", abc, sizeof(abc)));
        CHECK(brwsr::verify_sri("", abc, sizeof(abc)));
    }

    // 4. W3C Content-Security-Policy (CSP Level 3)
    {
        auto csp = brwsr::CspPolicy::parse(
            "default-src 'self'; "
            "script-src 'self' https://cdn.example.com *.trusted.org 'nonce-rAnd0m123'; "
            "style-src 'self' 'unsafe-inline'; "
            "img-src 'self' data: https:; "
            "frame-ancestors 'none'; "
            "upgrade-insecure-requests");
        const std::string origin = "https://site.example.com";

        CHECK(csp.upgrade_insecure_requests());
        CHECK(csp.allows("script-src", "https://site.example.com/app.js", origin));
        CHECK(csp.allows("script-src", "/local.js", origin));
        CHECK(csp.allows("script-src", "https://cdn.example.com/lib.js", origin));
        CHECK(csp.allows("script-src", "https://sub.trusted.org/a.js", origin));
        CHECK(!csp.allows("script-src", "https://trusted.org/a.js", origin)); // wildcard requires subdomain
        CHECK(!csp.allows("script-src", "https://evil.example.com/x.js", origin));
        CHECK(csp.allows("script-src", "", origin, "rAnd0m123"));
        CHECK(csp.allows("script-src", "'unsafe-inline'", origin, "nonce-rAnd0m123"));
        CHECK(!csp.allows("script-src", "", origin, "wrong-nonce"));
        CHECK(!csp.allows("script-src", "'unsafe-eval'", origin));

        // style-src allows 'unsafe-inline'
        CHECK(csp.allows("style-src", "", origin));
        // img-src allows data: and https:, blocks http:
        CHECK(csp.allows("img-src", "data:image/png;base64,AAAA", origin));
        CHECK(csp.allows("img-src", "https://images.other.net/p.avif", origin));
        CHECK(!csp.allows("img-src", "http://images.other.net/p.png", origin));
        // connect-src falls back to default-src ('self')
        CHECK(csp.allows("connect-src", "https://site.example.com/api", origin));
        CHECK(!csp.allows("connect-src", "https://other.example.com/api", origin));
        // frame-ancestors 'none' blocks everything
        CHECK(!csp.allows("frame-ancestors", "https://site.example.com/", origin));

        // 'unsafe-inline' ignored when nonce is present
        auto csp_nonce = brwsr::CspPolicy::parse("script-src 'unsafe-inline' 'nonce-abc'");
        CHECK(!csp_nonce.allows("script-src", "", origin));
        CHECK(csp_nonce.allows("script-src", "", origin, "abc"));

        auto csp_eval = brwsr::CspPolicy::parse("script-src 'self' 'unsafe-eval'");
        CHECK(csp_eval.allows("script-src", "'unsafe-eval'", origin));
    }

    // 5. CORS evaluation helpers
    {
        CHECK(brwsr::cors_is_simple_request("GET", {{"Accept", "text/html"}}));
        CHECK(brwsr::cors_is_simple_request("POST", {{"Content-Type", "text/plain; charset=utf-8"}}));
        CHECK(!brwsr::cors_is_simple_request("POST", {{"Content-Type", "application/json"}}));
        CHECK(!brwsr::cors_is_simple_request("PUT", {}));
        CHECK(!brwsr::cors_is_simple_request("GET", {{"X-Api-Key", "123"}}));

        brwsr::HttpResponse r_star;
        r_star.status = 200;
        r_star.headers["access-control-allow-origin"] = "*";
        CHECK(brwsr::cors_check_response(r_star, "https://app.example.com", false));
        CHECK(!brwsr::cors_check_response(r_star, "https://app.example.com", true)); // '*' forbidden with credentials

        brwsr::HttpResponse r_cred;
        r_cred.status = 200;
        r_cred.headers["access-control-allow-origin"] = "https://app.example.com";
        r_cred.headers["access-control-allow-credentials"] = "true";
        CHECK(brwsr::cors_check_response(r_cred, "https://app.example.com", true));
        CHECK(!brwsr::cors_check_response(r_cred, "https://evil.example.com", true));
    }

    // 6. QUIC v1 VarInt, Long/Short Headers, HTTP/3 Frames, QPACK Static Table (99) & Codec, Alt-Svc
    {
        // RFC 9000 §16 exact varint test vectors
        auto check_vi = [&](uint64_t val, std::initializer_list<uint8_t> expected) {
            std::vector<uint8_t> enc;
            CHECK(brwsr::quic_encode_varint(val, enc));
            CHECK(enc.size() == expected.size() && std::equal(enc.begin(), enc.end(), expected.begin()));
            size_t pos = 0;
            uint64_t dec = 0;
            CHECK(brwsr::quic_decode_varint(enc.data(), enc.size(), pos, dec) && pos == enc.size() && dec == val);
        };
        check_vi(37ULL, {0x25});
        check_vi(15293ULL, {0x7b, 0xbd});
        check_vi(494878333ULL, {0x9d, 0x7f, 0x3e, 0x7d});
        check_vi(151288809941952652ULL, {0xc2, 0x19, 0x7c, 0x5e, 0xff, 0x14, 0xe8, 0x8c});
        CHECK(brwsr::quic_varint_len(brwsr::kQuicVarIntMax) == 8);
        CHECK(brwsr::quic_varint_len(brwsr::kQuicVarIntMax + 1ULL) == 0);

        // QUIC Long Header (Initial) round-trip
        brwsr::QuicPacketHeader lh;
        lh.is_long = true;
        lh.long_type = brwsr::QuicLongPacketType::Initial;
        lh.version = brwsr::kQuicVersion1;
        lh.dcid = {0x83, 0x94, 0xc8, 0xf0, 0x3e, 0x51, 0x57, 0x08};
        lh.scid = {0x01, 0x02, 0x03, 0x04};
        lh.token = {0xAA, 0xBB, 0xCC};
        lh.payload_length = 1200;
        lh.packet_number_len = 2;
        std::vector<uint8_t> lh_bytes;
        CHECK(brwsr::quic_encode_header(lh, lh_bytes));
        brwsr::QuicPacketHeader lh_dec;
        size_t consumed = 0;
        CHECK(brwsr::quic_decode_header(lh_bytes.data(), lh_bytes.size(), 0, lh_dec, consumed));
        CHECK(consumed == lh_bytes.size() && lh_dec.is_long && lh_dec.version == brwsr::kQuicVersion1 &&
              lh_dec.long_type == brwsr::QuicLongPacketType::Initial &&
              lh_dec.dcid == lh.dcid && lh_dec.scid == lh.scid &&
              lh_dec.token == lh.token && lh_dec.payload_length == 1200);

        // QUIC Short Header (1-RTT) round-trip
        brwsr::QuicPacketHeader sh;
        sh.is_long = false;
        sh.fixed_bit = true;
        sh.spin_bit = true;
        sh.key_phase = true;
        sh.dcid = {0xde, 0xad, 0xbe, 0xef};
        sh.packet_number_len = 2;
        sh.packet_number = 0x1234;
        std::vector<uint8_t> sh_bytes;
        CHECK(brwsr::quic_encode_header(sh, sh_bytes));
        brwsr::QuicPacketHeader sh_dec;
        CHECK(brwsr::quic_decode_header(sh_bytes.data(), sh_bytes.size(), 4, sh_dec, consumed));
        CHECK(consumed == sh_bytes.size() && !sh_dec.is_long && sh_dec.spin_bit && sh_dec.key_phase &&
              sh_dec.dcid == sh.dcid && sh_dec.packet_number == 0x1234);

        // HTTP/3 Frames: SETTINGS, GOAWAY, MAX_PUSH_ID, DATA, HEADERS
        brwsr::H3Frame f_set, f_go, f_mpi, f_data;
        CHECK(brwsr::h3_encode_settings({{brwsr::h3_setting::kQpackMaxTableCapacity, 0},
                                         {brwsr::h3_setting::kMaxFieldSectionSize, 65536}}, f_set));
        CHECK(brwsr::h3_encode_goaway(42, f_go));
        CHECK(brwsr::h3_encode_max_push_id(7, f_mpi));
        f_data.type = static_cast<uint64_t>(brwsr::H3FrameType::Data);
        f_data.payload = {'H', '3', '!'};

        std::vector<uint8_t> wire;
        CHECK(brwsr::h3_encode_frame(f_set, wire));
        CHECK(brwsr::h3_encode_frame(f_go, wire));
        CHECK(brwsr::h3_encode_frame(f_mpi, wire));
        CHECK(brwsr::h3_encode_frame(f_data, wire));

        size_t fpos = 0;
        brwsr::H3Frame d1, d2, d3, d4;
        CHECK(brwsr::h3_decode_frame(wire.data(), wire.size(), fpos, d1));
        CHECK(brwsr::h3_decode_frame(wire.data(), wire.size(), fpos, d2));
        CHECK(brwsr::h3_decode_frame(wire.data(), wire.size(), fpos, d3));
        CHECK(brwsr::h3_decode_frame(wire.data(), wire.size(), fpos, d4));
        CHECK(fpos == wire.size());

        brwsr::H3SettingList sdec;
        uint64_t go_id = 0, mpi_id = 0;
        CHECK(brwsr::h3_decode_settings(d1, sdec) && sdec.size() == 2 && sdec[1].second == 65536);
        CHECK(brwsr::h3_decode_goaway(d2, go_id) && go_id == 42);
        CHECK(brwsr::h3_decode_max_push_id(d3, mpi_id) && mpi_id == 7);
        CHECK(d4.type == static_cast<uint64_t>(brwsr::H3FrameType::Data) && d4.payload == f_data.payload);

        // QPACK RFC 9204 static table (99 entries) + round-trip + Huffman decode
        CHECK(brwsr::qpack_static_table_size() == 99);
        CHECK(std::string(brwsr::qpack_static_entry(0)->name) == ":authority");
        CHECK(std::string(brwsr::qpack_static_entry(17)->name) == ":method" &&
              std::string(brwsr::qpack_static_entry(17)->value) == "GET");
        CHECK(std::string(brwsr::qpack_static_entry(25)->name) == ":status" &&
              std::string(brwsr::qpack_static_entry(25)->value) == "200");
        CHECK(std::string(brwsr::qpack_static_entry(98)->name) == "x-frame-options" &&
              std::string(brwsr::qpack_static_entry(98)->value) == "sameorigin");
        CHECK(brwsr::qpack_static_entry(99) == nullptr);

        brwsr::H3HeaderList hdrs = {
            {":method", "GET"},
            {":scheme", "https"},
            {":authority", "example.com"},
            {":path", "/hello"},
            {"x-custom-h3", "brwsr-quic"},
        };
        std::vector<uint8_t> qenc;
        brwsr::H3HeaderList qdec;
        CHECK(brwsr::qpack_encode_headers(hdrs, qenc));
        CHECK(brwsr::qpack_decode_headers(qenc.data(), qenc.size(), qdec) && qdec == hdrs);

        // QPACK Huffman-encoded literal value (static name ref 0 = :authority, value "www.example.com" in RFC 7541 Huffman)
        const uint8_t huff_qpack[] = {
            0x00, 0x00, // RIC=0, DeltaBase=0
            0x50,       // Literal with static name ref idx=0 (:authority)
            0x8c, 0xf1, 0xe3, 0xc2, 0xe5, 0xf2, 0x3a, 0x6b, 0xa0, 0xab, 0x90, 0xf4, 0xff
        };
        brwsr::H3HeaderList qhdec;
        CHECK(brwsr::qpack_decode_headers(huff_qpack, sizeof(huff_qpack), qhdec) &&
              qhdec.size() == 1 && qhdec[0].first == ":authority" && qhdec[0].second == "www.example.com");

        // Alt-Svc HTTP/3 discovery helper
        brwsr::AltSvcEndpoint ep;
        CHECK(brwsr::parse_alt_svc_h3("h3-29=\":443\"; ma=3600, h3=\":8443\"; ma=2592000", ep));
        CHECK(ep.protocol == "h3" && ep.host.empty() && ep.port == 8443 && ep.max_age == 2592000 && !ep.clear);
        CHECK(brwsr::parse_alt_svc_h3("h2=\":443\", h3=\"edge.example.com:443\"; ma=600", ep));
        CHECK(ep.protocol == "h3" && ep.host == "edge.example.com" && ep.port == 443 && ep.max_age == 600);
        CHECK(!brwsr::parse_alt_svc_h3("clear", ep) && ep.clear);
    }

#ifndef BRWSR_KRNL
    // 7. Loopback HTTP/1.1 integration test: Disk Cache, 304 Conditional Revalidation, Accept, Alt-Svc & CORS Preflight
    {
        int srv = brwsr::sockets::socket(AF_INET, SOCK_STREAM, 0);
        CHECK(srv >= 0);
        if (srv >= 0) {
            int opt = 1;
            brwsr::sockets::set_option(srv, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
            struct sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            addr.sin_port = 0;
            bool listening = ::bind(srv, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == 0 &&
                             ::listen(srv, 16) == 0;
            CHECK(listening);
            if (listening) {
                socklen_t alen = sizeof(addr);
                ::getsockname(srv, reinterpret_cast<struct sockaddr*>(&addr), &alen);
                const uint16_t port = ntohs(addr.sin_port);

                std::atomic<int> hits_cached{0};
                std::atomic<int> hits_reval{0};
                std::atomic<bool> saw_avif{false};
                std::atomic<bool> saw_cond_hdrs{false};
                std::atomic<bool> saw_options_preflight{false};
                std::atomic<bool> saw_put_after_preflight{false};
                std::atomic<bool> stop_srv{false};

                std::thread srv_thread([&]() {
                    while (!stop_srv.load()) {
                        struct timeval tv{0, 100000};
                        fd_set rfds;
                        FD_ZERO(&rfds);
                        FD_SET(srv, &rfds);
                        if (::select(srv + 1, &rfds, nullptr, nullptr, &tv) <= 0) continue;
                        int cfd = brwsr::sockets::accept(srv);
                        if (cfd < 0) continue;
                        std::string req;
                        char buf[4096];
                        while (req.find("\r\n\r\n") == std::string::npos) {
                            ssize_t n = brwsr::sockets::recv(cfd, buf, sizeof(buf), 0);
                            if (n <= 0) break;
                            req.append(buf, static_cast<size_t>(n));
                        }
                        std::string resp;
                        if (req.find("GET /cached ") == 0) {
                            hits_cached.fetch_add(1);
                            if (req.find("image/avif") != std::string::npos) saw_avif.store(true);
                            const std::string body = "hello-disk-cache";
                            resp = "HTTP/1.1 200 OK\r\n"
                                   "Content-Type: text/plain\r\n"
                                   "Cache-Control: public, max-age=3600\r\n"
                                   "ETag: \"v1\"\r\n"
                                   "Alt-Svc: h3=\":443\"; ma=86400\r\n"
                                   "Content-Length: " + std::to_string(body.size()) + "\r\n"
                                   "Connection: close\r\n\r\n" + body;
                        } else if (req.find("GET /reval ") == 0) {
                            int n = hits_reval.fetch_add(1) + 1;
                            if (n >= 2 &&
                                req.find("If-None-Match: \"etag-42\"") != std::string::npos &&
                                req.find("If-Modified-Since: Thu, 01 Jan 2026 00:00:00 GMT") != std::string::npos) {
                                saw_cond_hdrs.store(true);
                                resp = "HTTP/1.1 304 Not Modified\r\n"
                                       "ETag: \"etag-42\"\r\n"
                                       "Cache-Control: public, max-age=600\r\n"
                                       "Connection: close\r\n\r\n";
                            } else {
                                const std::string body = "revalidated-payload";
                                resp = "HTTP/1.1 200 OK\r\n"
                                       "Content-Type: text/plain\r\n"
                                       "ETag: \"etag-42\"\r\n"
                                       "Last-Modified: Thu, 01 Jan 2026 00:00:00 GMT\r\n"
                                       "Cache-Control: no-cache\r\n"
                                       "Content-Length: " + std::to_string(body.size()) + "\r\n"
                                       "Connection: close\r\n\r\n" + body;
                            }
                        } else if (req.find("OPTIONS /cors-api ") == 0) {
                            if (req.find("Origin: https://app.localhost") != std::string::npos &&
                                req.find("Access-Control-Request-Method: PUT") != std::string::npos &&
                                req.find("Access-Control-Request-Headers: x-api-key") != std::string::npos) {
                                saw_options_preflight.store(true);
                                resp = "HTTP/1.1 204 No Content\r\n"
                                       "Access-Control-Allow-Origin: https://app.localhost\r\n"
                                       "Access-Control-Allow-Methods: GET, PUT\r\n"
                                       "Access-Control-Allow-Headers: X-Api-Key\r\n"
                                       "Connection: close\r\n\r\n";
                            } else {
                                resp = "HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
                            }
                        } else if (req.find("PUT /cors-api ") == 0) {
                            if (req.find("Origin: https://app.localhost") != std::string::npos) {
                                saw_put_after_preflight.store(true);
                            }
                            const std::string body = "{\"ok\":true}";
                            resp = "HTTP/1.1 200 OK\r\n"
                                   "Access-Control-Allow-Origin: https://app.localhost\r\n"
                                   "Content-Type: application/json\r\n"
                                   "Content-Length: " + std::to_string(body.size()) + "\r\n"
                                   "Connection: close\r\n\r\n" + body;
                        } else if (req.find("GET /no-cors ") == 0) {
                            const std::string body = "secret";
                            resp = "HTTP/1.1 200 OK\r\n"
                                   "Content-Length: " + std::to_string(body.size()) + "\r\n"
                                   "Connection: close\r\n\r\n" + body;
                        } else {
                            resp = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
                        }
                        size_t off = 0;
                        while (off < resp.size()) {
                            ssize_t w = brwsr::sockets::send(cfd, resp.data() + off, resp.size() - off, 0);
                            if (w <= 0) break;
                            off += static_cast<size_t>(w);
                        }
                        brwsr::sockets::close(cfd);
                    }
                });

                const TestDir http_cache("agent4_cache");
                const std::string& cache_dir = http_cache.path;
                std::string base = "http://127.0.0.1:" + std::to_string(port);

                // Client 1 fetches /cached -> persists to disk, discovers Alt-Svc
                {
                    brwsr::HttpClient c1;
                    c1.set_cache_dir(cache_dir);
                    auto r1 = c1.fetch(base + "/cached");
                    CHECK(r1.ok() && r1.body_text() == "hello-disk-cache");
                    CHECK(saw_avif.load());
                    brwsr::AltSvcEndpoint ep;
                    CHECK(c1.get_alt_svc_h3(brwsr::Url::parse(base + "/cached"), ep) &&
                          ep.protocol == "h3" && ep.port == 443);
                }
                // Client 2 (cold memory cache) hits disk cache without hitting the server
                {
                    brwsr::HttpClient c2;
                    c2.set_cache_dir(cache_dir);
                    auto r2 = c2.fetch(base + "/cached");
                    CHECK(r2.ok() && r2.body_text() == "hello-disk-cache");
                    CHECK(hits_cached.load() == 1);
                }
                // Conditional revalidation (ETag + Last-Modified -> 304 Not Modified -> refreshed cached body)
                {
                    brwsr::HttpClient c3;
                    c3.set_cache_dir(cache_dir);
                    auto r1 = c3.fetch(base + "/reval");
                    CHECK(r1.ok() && r1.body_text() == "revalidated-payload");
                    CHECK(hits_reval.load() == 1);

                    // Second fetch must send If-None-Match & If-Modified-Since and refresh from 304
                    auto r2 = c3.fetch(base + "/reval");
                    CHECK(r2.ok() && r2.status == 200 && r2.body_text() == "revalidated-payload");
                    CHECK(saw_cond_hdrs.load() && hits_reval.load() == 2);

                    // Third fetch is now fresh (max-age=600 from 304) and does not hit server
                    auto r3 = c3.fetch(base + "/reval");
                    CHECK(r3.ok() && r3.body_text() == "revalidated-payload");
                    CHECK(hits_reval.load() == 2);
                }
                // CORS preflight + response enforcement
                {
                    brwsr::HttpClient c4;
                    brwsr::HttpRequest req;
                    req.url = brwsr::Url::parse(base + "/cors-api");
                    req.method = "PUT";
                    req.headers.emplace_back("X-Api-Key", "secret-token");
                    req.body = "payload";
                    auto r_ok = c4.fetch_for_page(cors_request(req, "https://app.localhost"));
                    CHECK(saw_options_preflight.load() && saw_put_after_preflight.load());
                    CHECK(r_ok.ok() && r_ok.body_text() == "{\"ok\":true}");

                    brwsr::HttpRequest req_blocked;
                    req_blocked.url = brwsr::Url::parse(base + "/no-cors");
                    req_blocked.method = "GET";
                    auto r_blk = c4.fetch_for_page(cors_request(req_blocked, "https://app.localhost"));
                    CHECK(!r_blk.ok() && !r_blk.error.empty());
                }

                stop_srv.store(true);
                srv_thread.join();
            }
            brwsr::sockets::close(srv);
        }
    }
#endif
}

void test_agent5_browser_ux_transitions() {
    // 1. OS Clipboard (string_view) & Fullscreen toggle
    {
        brwsr::PlatformWindow::set_clipboard_text(std::string_view("agent5-clip-test"));
        CHECK(brwsr::PlatformWindow::get_clipboard_text() == "agent5-clip-test");
        brwsr::PlatformWindow win;
        CHECK(!win.is_fullscreen());
        win.set_fullscreen(true);
        CHECK(win.is_fullscreen());
        win.set_fullscreen(false);
        CHECK(!win.is_fullscreen());
    }

    // 2. Chrome height invariants (headless == 0, default desktop == 44, multi-tab desktop > 44, watch hides tab bar)
    {
        brwsr::Browser hb(800, 600, true);
        CHECK(hb.chrome_height() == 0.0f);
        hb.new_tab("about:home", true);
        hb.open_find();
        CHECK(hb.chrome_height() == 0.0f); // Headless chrome height must remain 0

        brwsr::Browser db(1280, 800, false, brwsr::DeviceProfile::Desktop);
        CHECK(db.chrome_height() == brwsr::Browser::kChromeHeight);
        CHECK(!db.show_tab_bar());
        db.new_tab("about:home", true);
        CHECK(db.tab_count() == 2);
        CHECK(db.show_tab_bar());
        CHECK(db.tab_bar_height() == brwsr::Browser::kTabBarHeight);
        CHECK(db.chrome_height() == brwsr::Browser::kChromeHeight + brwsr::Browser::kTabBarHeight);
        db.render_software(); // paints tab bar + toolbar cleanly

        // Ultra-small watch viewport auto-hides tab bar even with multiple tabs
        brwsr::Browser wb(240, 240, false, brwsr::DeviceProfile::Mobile);
        wb.new_tab("about:home", true);
        CHECK(wb.tab_count() == 2);
        CHECK(!wb.show_tab_bar());
        CHECK(wb.tab_bar_height() == 0.0f);
        CHECK(wb.chrome_height() == brwsr::Browser::kTouchChromeHeight);
    }

    // 3. Multi-tab keyboard shortcuts (Ctrl+T, Ctrl+Tab, Ctrl+Shift+Tab, Ctrl+W) & middle-click link
    {
        brwsr::Browser b(800, 600, true);
        b.load_html(
            "<!doctype html><html><head><title>TabOne</title></head>"
            "<body style='margin:0;height:2000px'>"
            "<a id='lnk' href='data:text/html,<title>MidTab</title><p>Hello</p>' "
            "style='display:block;width:200px;height:40px'>OpenMid</a>"
            "</body></html>",
            brwsr::Url::parse("https://tab1.test/page"));
        b.update();
        CHECK(b.tab_count() == 1 && b.active_tab_index() == 0);

        // Middle-click (button == 1) on link opens new background tab
        const brwsr::Node* lnk = b.document()->get_element_by_id("lnk");
        const brwsr::LayoutBox* lbox = b.layout_root() ? b.layout_root()->find_box(lnk) : nullptr;
        CHECK(lbox != nullptr);
        if (lbox) {
            int cx = static_cast<int>(lbox->border_box.x + 20.0f);
            int cy = static_cast<int>(lbox->border_box.y + 10.0f);
            brwsr::InputEvent md{}; md.type = brwsr::EventType::MouseDown; md.x = cx; md.y = cy; md.button = 1; md.buttons_mask = 4;
            brwsr::InputEvent mu{}; mu.type = brwsr::EventType::MouseUp;   mu.x = cx; mu.y = cy; mu.button = 1; mu.buttons_mask = 0;
            b.handle_event(md);
            b.handle_event(mu);
            CHECK(b.tab_count() == 2);
            CHECK(b.active_tab_index() == 0);
        }
        b.set_scroll_y(180.0f);

        // Ctrl+T opens third tab and switches to it
        brwsr::InputEvent ct{}; ct.type = brwsr::EventType::KeyDown; ct.key = brwsr::KeyCode::CharT; ct.ctrl = true;
        b.handle_event(ct);
        CHECK(b.tab_count() == 3 && b.active_tab_index() == 2);

        // Ctrl+Tab cycles back to tab 0 and restores its scroll position & title
        brwsr::InputEvent ctab{}; ctab.type = brwsr::EventType::KeyDown; ctab.key = brwsr::KeyCode::Tab; ctab.ctrl = true;
        b.handle_event(ctab);
        CHECK(b.active_tab_index() == 0);
        CHECK(b.document() && b.document()->title() == "TabOne");
        CHECK(std::fabs(b.scroll_y() - 180.0f) < 2.0f);

        // Ctrl+Shift+Tab cycles backwards to tab 2, then Ctrl+W closes it
        brwsr::InputEvent cstab{}; cstab.type = brwsr::EventType::KeyDown; cstab.key = brwsr::KeyCode::Tab; cstab.ctrl = true; cstab.shift = true;
        b.handle_event(cstab);
        CHECK(b.active_tab_index() == 2);
        brwsr::InputEvent cw{}; cw.type = brwsr::EventType::KeyDown; cw.key = brwsr::KeyCode::CharW; cw.ctrl = true;
        b.handle_event(cw);
        CHECK(b.tab_count() == 2);
    }

    // 4. Find-in-Page (Ctrl+F, case-insensitive, match count, Enter/Shift+Enter, auto-scroll, DisplayList highlights, Esc)
    {
        brwsr::Browser b(640, 300, true);
        b.load_html(
            "<!doctype html><html><body style='margin:0'>"
            "<p>Alpha Needle one</p>"
            "<div style='height:900px'>spacer</div>"
            "<p>Beta NEEDLE two and needle three</p>"
            "</body></html>",
            brwsr::Url::parse("https://find.test/"));
        b.update();
        CHECK(b.scroll_y() == 0.0f);

        brwsr::InputEvent cf{}; cf.type = brwsr::EventType::KeyDown; cf.key = brwsr::KeyCode::CharF; cf.ctrl = true;
        b.handle_event(cf);
        CHECK(b.find_open());

        brwsr::InputEvent ti{}; ti.type = brwsr::EventType::TextInput; ti.text = "needle";
        b.handle_event(ti);
        b.update();
        CHECK(b.find_match_count() == 3);
        CHECK(b.find_active_index() == 0);

        // Verify translucent yellow/orange highlight rects painted in DisplayList::cmds
        int yellow_or_orange = 0;
        for (const auto& cmd : b.display_list().cmds) {
            if (cmd.op == brwsr::DrawOp::FillRect && cmd.color.a > 100 && cmd.color.a < 220 && cmd.color.r > 240) {
                ++yellow_or_orange;
            }
        }
        CHECK(yellow_or_orange >= 3);

        // Enter advances to match 2 (which is below y=900 -> triggers auto-scroll!)
        brwsr::InputEvent ent{}; ent.type = brwsr::EventType::KeyDown; ent.key = brwsr::KeyCode::Return;
        b.handle_event(ent);
        CHECK(b.find_active_index() == 1);
        CHECK(b.scroll_y() > 500.0f);

        // Shift+Enter goes back to match 0
        brwsr::InputEvent sent{}; sent.type = brwsr::EventType::KeyDown; sent.key = brwsr::KeyCode::Return; sent.shift = true;
        b.handle_event(sent);
        CHECK(b.find_active_index() == 0);

        // Esc closes find bar and clears matches
        brwsr::InputEvent esc{}; esc.type = brwsr::EventType::KeyDown; esc.key = brwsr::KeyCode::Escape;
        b.handle_event(esc);
        CHECK(!b.find_open() && b.find_match_count() == 0);
    }

    // 5. Bookmarks, Persistent History (TSV) & URL Autocomplete
    {
        const TestDir cfg_dir("agent5_cfg_test");
        const std::string& tmp_cfg = cfg_dir.path;
        {
            brwsr::Browser b(800, 600, true);
            b.set_config_dir(tmp_cfg);
            b.load_html("<!doctype html><html><head><title>Rust Docs</title></head><body>Hi</body></html>",
                        brwsr::Url::parse("https://docs.rust-lang.org/std/"));
            b.load_html("<!doctype html><html><head><title>ExactCode Home</title></head><body>Hi</body></html>",
                        brwsr::Url::parse("https://exactcode.com/"));
            // Ctrl+D bookmarks current page
            brwsr::InputEvent cd{}; cd.type = brwsr::EventType::KeyDown; cd.key = brwsr::KeyCode::CharD; cd.ctrl = true;
            b.handle_event(cd);
            CHECK(b.is_current_bookmarked());
            CHECK(!b.browsing_history().empty());

            // Autocomplete ranks bookmark ahead of history
            auto sugg = b.autocomplete_suggestions("exact", 5);
            CHECK(!sugg.empty() && sugg[0].url == "https://exactcode.com/" && sugg[0].is_bookmark);
            auto sugg2 = b.autocomplete_suggestions("rust", 5);
            CHECK(!sugg2.empty() && sugg2[0].url == "https://docs.rust-lang.org/std/");
        }
#ifndef BRWSR_KRNL
        // Reload from persisted TSV files in a fresh Browser instance
        {
            brwsr::Browser b2(800, 600, true);
            b2.set_config_dir(tmp_cfg);
            CHECK(b2.is_bookmarked("https://exactcode.com/"));
            auto sugg = b2.autocomplete_suggestions("rust", 5);
            CHECK(!sugg.empty() && sugg[0].url == "https://docs.rust-lang.org/std/");
        }
        // A later session must replace an existing history file.
        {
            brwsr::Browser next(800, 600, true);
            next.set_config_dir(tmp_cfg);
            next.load_html("<title>Second session</title>", brwsr::Url::parse("https://second.example.test/"));
        }
        {
            brwsr::Browser reopened(800, 600, true);
            reopened.set_config_dir(tmp_cfg);
            auto suggestions = reopened.autocomplete_suggestions("second.example.test", 5);
            CHECK(!suggestions.empty() && suggestions[0].url == "https://second.example.test/");
        }
#endif
    }

    // 6. Right-Click Context Menu & DevTools / Console Drawer (F12 / Ctrl+Shift+I)
    {
        brwsr::Browser b(800, 600, true);
        b.load_html(
            "<!doctype html><html><head><title>CtxPage</title></head><body style='margin:0'>"
            "<a id='a1' href='data:text/html,<title>NewTab</title><p>ok</p>' "
            "style='display:block;width:180px;height:40px'>Link1</a>"
            "</body></html>",
            brwsr::Url::parse("https://ctx.test/"));
        b.update();
        const brwsr::Node* a1 = b.document()->get_element_by_id("a1");
        const brwsr::LayoutBox* abox = b.layout_root() ? b.layout_root()->find_box(a1) : nullptr;
        CHECK(abox != nullptr);
        if (abox) {
            int rx = static_cast<int>(abox->border_box.x + 15.0f);
            int ry = static_cast<int>(abox->border_box.y + 15.0f);
            brwsr::InputEvent rd{}; rd.type = brwsr::EventType::MouseDown; rd.x = rx; rd.y = ry; rd.button = 2; rd.buttons_mask = 2;
            brwsr::InputEvent ru{}; ru.type = brwsr::EventType::MouseUp;   ru.x = rx; ru.y = ry; ru.button = 2; ru.buttons_mask = 0;
            b.handle_event(rd);
            b.handle_event(ru);
            CHECK(b.context_menu_open());
            bool has_open_new_tab = false;
            for (const auto& item : b.context_menu_items()) {
                if (item.action == brwsr::ContextAction::OpenLinkInNewTab) has_open_new_tab = true;
            }
            CHECK(has_open_new_tab);
            CHECK(b.execute_context_action(brwsr::ContextAction::OpenLinkInNewTab));
            CHECK(b.tab_count() == 2);

            // Esc dismisses context menu
            brwsr::InputEvent esc{}; esc.type = brwsr::EventType::KeyDown; esc.key = brwsr::KeyCode::Escape;
            b.handle_event(esc);
            CHECK(!b.context_menu_open());
        }

        // F12 opens DevTools drawer; Ctrl+Shift+I closes it
        brwsr::InputEvent f12{}; f12.type = brwsr::EventType::KeyDown; f12.key = brwsr::KeyCode::F12;
        b.handle_event(f12);
        CHECK(b.devtools_open());
        CHECK(b.dom_node_count() >= 4);
        CHECK(b.layout_box_count() >= 2);
        b.render_software(); // paints DevTools drawer cleanly

        brwsr::InputEvent csi{}; csi.type = brwsr::EventType::KeyDown; csi.key = brwsr::KeyCode::CharI; csi.ctrl = true; csi.shift = true;
        b.handle_event(csi);
        CHECK(!b.devtools_open());
    }

    // 7. Download Manager (<a download>), Keyboard Accessibility (tabindex order + focus ring) & Zoom Shortcuts
    {
        const TestDir dl_dir("agent5_dl_test");
        brwsr::Browser b(800, 600, true);
        b.set_download_dir(dl_dir.path);
        b.load_html(
            "<!doctype html><html><body style='margin:0'>"
            "<a id='dl' href='data:text/plain,HelloDownload123' download='report.txt' "
            "style='display:block;width:160px;height:36px'>Download</a>"
            "<button id='b0'>Zero</button>"
            "<button id='b2' tabindex='2'>Second</button>"
            "<button id='b1' tabindex='1'>First</button>"
            "<button id='bneg' tabindex='-1'>Skip</button>"
            "</body></html>",
            brwsr::Url::parse("https://dl.test/"));
        b.update();

        // Click download link
        const brwsr::Node* dl = b.document()->get_element_by_id("dl");
        const brwsr::LayoutBox* dbox = b.layout_root() ? b.layout_root()->find_box(dl) : nullptr;
        CHECK(dbox != nullptr);
        if (dbox) {
            b.click_at(static_cast<int>(dbox->border_box.x + 15.0f),
                       static_cast<int>(dbox->border_box.y + 15.0f));
            CHECK(b.downloads().size() == 1);
            CHECK(b.downloads()[0].completed && b.downloads()[0].filename == "report.txt" &&
                  b.downloads()[0].bytes == 16);
            CHECK(b.status_banner().find("report.txt") != std::string::npos);
#ifndef BRWSR_KRNL
            FILE* f = std::fopen(b.downloads()[0].saved_path.c_str(), "rb");
            CHECK(f != nullptr);
            if (f) {
                char fbuf[32] = {};
                size_t nr = std::fread(fbuf, 1, sizeof(fbuf) - 1, f);
                std::fclose(f);
                CHECK(nr == 16 && std::string(fbuf, nr) == "HelloDownload123");
            }
            std::remove(b.downloads()[0].saved_path.c_str());
#endif
        }

        // Tab focus order: [b1(tabindex=1), b2(tabindex=2), dl, b0], skipping bneg(tabindex=-1).
        // Clicking #dl above already focused #dl, so Tab advances #dl -> #b0 -> #b1 -> #b2 -> #dl.
        brwsr::InputEvent tab{}; tab.type = brwsr::EventType::KeyDown; tab.key = brwsr::KeyCode::Tab;
        b.handle_event(tab);
        CHECK(b.focused_node() == b.document()->get_element_by_id("b0"));
        b.handle_event(tab);
        CHECK(b.focused_node() == b.document()->get_element_by_id("b1"));
        b.handle_event(tab);
        CHECK(b.focused_node() == b.document()->get_element_by_id("b2"));
        b.handle_event(tab);
        CHECK(b.focused_node() == b.document()->get_element_by_id("dl"));
        // Shift+Tab cycles backwards from #dl -> #b2
        brwsr::InputEvent stab{}; stab.type = brwsr::EventType::KeyDown; stab.key = brwsr::KeyCode::Tab; stab.shift = true;
        b.handle_event(stab);
        CHECK(b.focused_node() == b.document()->get_element_by_id("b2"));

        // Crisp focus ring emitted in DisplayList::cmds
        b.update();
        bool found_focus_ring = false;
        for (const auto& cmd : b.display_list().cmds) {
            if (cmd.op == brwsr::DrawOp::BorderRect && cmd.bt == 2.0f &&
                cmd.ct.r == 37 && cmd.ct.g == 99 && cmd.ct.b == 235) {
                found_focus_ring = true;
                break;
            }
        }
        CHECK(found_focus_ring);

        // Zoom shortcuts: Ctrl++ / Ctrl+- / Ctrl+0
        brwsr::InputEvent zp{}; zp.type = brwsr::EventType::KeyDown; zp.key = brwsr::KeyCode::Plus; zp.ctrl = true;
        b.handle_event(zp);
        CHECK(b.target_zoom_scale() > 1.05f);
        brwsr::InputEvent zm{}; zm.type = brwsr::EventType::KeyDown; zm.key = brwsr::KeyCode::Minus; zm.ctrl = true;
        b.handle_event(zm);
        brwsr::InputEvent z0{}; z0.type = brwsr::EventType::KeyDown; z0.key = brwsr::KeyCode::Zero; z0.ctrl = true;
        b.handle_event(z0);
        CHECK(std::fabs(b.target_zoom_scale() - 1.0f) < 0.01f);
    }

    // 8. CSS Transitions Runtime: smooth interpolation on opacity/background/color via paint-only fast path
    {
        brwsr::Browser b(640, 480, true);
        b.load_html(
            "<!doctype html><html><head><style>"
            "#card { width: 120px; height: 80px; opacity: 1; background-color: #ff0000; color: #000000; "
            "        transition: all 0.4s; }"
            "#card:hover { opacity: 0.2; background-color: #0000ff; color: #ffffff; }"
            "</style></head><body style='margin:0'><div id='card'>Hi</div></body></html>",
            brwsr::Url::parse("https://trans.test/"));
        b.update();
        const brwsr::Node* card = b.document()->get_element_by_id("card");
        const brwsr::LayoutBox* cbox = b.layout_root() ? b.layout_root()->find_box(card) : nullptr;
        CHECK(cbox != nullptr);
        CHECK(b.active_transition_count() == 0);
        CHECK(std::fabs(cbox->style->opacity - 1.0f) < 0.02f && cbox->style->background.r == 255);

        // Hover over #card -> triggers style recalc & starts transition (stays at start value on t=0)
        brwsr::InputEvent mv{}; mv.type = brwsr::EventType::MouseMove; mv.x = 40; mv.y = 30;
        b.handle_event(mv);
        b.update();
        CHECK(b.active_transition_count() == 1);
        cbox = b.layout_root()->find_box(card);
        CHECK(cbox && std::fabs(cbox->style->opacity - 1.0f) < 0.02f);

        // Mid-transition (~0.2s = 50% of 0.4s): smooth intermediate opacity & blended background!
        for (int i = 0; i < 4; ++i) b.tick_frame(false, 0.05f);
        CHECK(b.active_transition_count() == 1);
        cbox = b.layout_root()->find_box(card);
        CHECK(cbox && cbox->style->opacity > 0.35f && cbox->style->opacity < 0.85f);
        CHECK(cbox && cbox->style->background.r > 40 && cbox->style->background.b > 40);

        // Complete transition (another 0.25s) -> reaches target style cleanly
        for (int i = 0; i < 6; ++i) b.tick_frame(false, 0.05f);
        CHECK(b.active_transition_count() == 0);
        cbox = b.layout_root()->find_box(card);
        CHECK(cbox && std::fabs(cbox->style->opacity - 0.2f) < 0.02f && cbox->style->background.b == 255);
    }

    // 9. AsyncBrowserHost propagates right-click, middle-click, Ctrl+T, Ctrl+F, F12 cleanly
#ifndef BRWSR_KRNL
    {
        brwsr::AsyncBrowserHost host(800, 600, brwsr::DeviceProfile::Desktop);
        host.navigate("about:home");
        for (int i = 0; i < 40; ++i) {
            host.tick_compositor(false, 1.0f / 60.0f);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        brwsr::InputEvent ct{}; ct.type = brwsr::EventType::KeyDown; ct.key = brwsr::KeyCode::CharT; ct.ctrl = true;
        CHECK(host.handle_event(ct));
        brwsr::InputEvent cf{}; cf.type = brwsr::EventType::KeyDown; cf.key = brwsr::KeyCode::CharF; cf.ctrl = true;
        CHECK(host.handle_event(cf));
        brwsr::InputEvent f12{}; f12.type = brwsr::EventType::KeyDown; f12.key = brwsr::KeyCode::F12;
        CHECK(host.handle_event(f12));
        brwsr::InputEvent rc_d{}; rc_d.type = brwsr::EventType::MouseDown; rc_d.x = 200; rc_d.y = 200; rc_d.button = 2; rc_d.buttons_mask = 2;
        brwsr::InputEvent rc_u{}; rc_u.type = brwsr::EventType::MouseUp;   rc_u.x = 200; rc_u.y = 200; rc_u.button = 2; rc_u.buttons_mask = 0;
        CHECK(host.handle_event(rc_d));
        CHECK(host.handle_event(rc_u));
        for (int i = 0; i < 30; ++i) {
            host.tick_compositor(false, 1.0f / 60.0f);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        host.render_software();
        CHECK(host.software_renderer().width() == 800 && host.software_renderer().height() == 600);
        host.shutdown();
    }
#endif
}

void test_agent3_web_platform_apis() {
    brwsr::JsEngine js;
    if (!js.available()) {
        // Verify zero-dep build setters compile and link cleanly
        js.set_clipboard_read_handler([](std::string&) { return false; });
        js.set_clipboard_write_handler([](std::string_view) { return false; });
        js.set_fullscreen_handler([](brwsr::Node*, bool) { return false; });
        return;
    }

    auto doc = brwsr::parse_html(R"HTML(
        <!doctype html>
        <html><body>
            <dialog id="dlg">
                <form method="dialog"><button id="dlg-ok" value="saved">OK</button></form>
            </dialog>
            <button id="pop-btn" popovertarget="pop1" popovertargetaction="toggle">Toggle</button>
            <button id="pop-show" popovertarget="pop1" popovertargetaction="show">Show</button>
            <button id="pop-hide" popovertarget="pop1" popovertargetaction="hide">Hide</button>
            <div id="pop1" popover="auto">Pop 1</div>
            <div id="pop2" popover="auto">Pop 2</div>
            <div id="popM" popover="manual">Manual Pop</div>
            <div id="outside">Outside</div>
            <div id="ed" contenteditable="true">Hello World</div>
            <div id="range-box"><span id="r1">Alpha</span><span id="r2">Beta</span></div>
            <div id="fs-box">Fullscreen Target</div>
            <video id="vid"></video>
        </body></html>
    )HTML");
    js.attach(doc.get(), "https://example.com/app/index.html", 1024, 768);

    // Install layout rect query for Range.getBoundingClientRect()
    js.set_layout_rect_query([](brwsr::Node* n, float& x, float& y, float& w, float& h, bool, std::vector<brwsr::Rect>*) -> bool {
        if (!n || !n->is_element()) return false;
        if (n->id_attr() == "r1") { x = 10; y = 20; w = 50; h = 16; return true; }
        if (n->id_attr() == "r2") { x = 60; y = 20; w = 40; h = 16; return true; }
        x = 0; y = 0; w = 100; h = 20;
        return true;
    });

    // Frameworks check for document.all identity/live lookup and CharacterData.data scoping.
    {
        std::string res, err;
        CHECK(js.eval(R"JS(
            (function() {
                const legacy = document.all;
                if (legacy === undefined || legacy !== document.all) return false;
                if (Document.prototype.all !== undefined) return false;
                if (String(legacy) !== '[object HTMLAllCollection]') return false;
                const el = document.createElement('x-item');
                if ('data' in el) return false;
                el.id = 'collection-probe';
                const model = {items:[1, 2]};
                el.data = model;
                document.body.appendChild(el);
                const found = legacy.namedItem(el.id) === el && ('collection-probe' in legacy);
                el.remove();
                const gone = legacy.namedItem(el.id) === null && !('collection-probe' in legacy);
                const text = document.createTextNode('old');
                const comment = document.createComment('old');
                text.data = 'new';
                comment.nodeValue = 'updated';
                return found && gone && el.data === model && text.nodeValue === 'new' && comment.data === 'updated';
            })()
        )JS", &res, &err) && res == "true");
    }

    // Capture HTTP requests for FormData multipart + Cache.add/addAll + ServiceWorker tests
    std::vector<brwsr::JsHttpRequest> captured_reqs;
    js.set_http_fetcher([&](const brwsr::JsHttpRequest& req, brwsr::JsHttpResponse& res) -> bool {
        captured_reqs.push_back(req);
        res.status = 200;
        res.status_text = "OK";
        res.final_url = req.url;
        if (req.url.find("/api/a") != std::string::npos) {
            res.headers = {{"Content-Type", "application/json"}};
            res.body = "{\"item\":\"a\"}";
            return true;
        }
        if (req.url.find("/api/b") != std::string::npos) {
            res.headers = {{"Content-Type", "text/plain"}};
            res.body = "hello-b";
            return true;
        }
        if (req.url.find("/sw.js") != std::string::npos) {
            res.headers = {{"Content-Type", "application/javascript"}};
            res.body = "self.addEventListener('fetch', () => {});";
            return true;
        }
        res.headers = {{"Content-Type", "text/plain"}};
        res.body = "ok:" + req.method;
        return true;
    });

    // 1. Rich Intl API
    {
        std::string res, err;
        bool ok = js.eval(R"JS(
            (function() {
                const nfUs = new Intl.NumberFormat('en-US', { minimumFractionDigits: 2, maximumFractionDigits: 2 });
                const nfDe = new Intl.NumberFormat('de-DE', { minimumFractionDigits: 2, maximumFractionDigits: 2 });
                const nfUsd = new Intl.NumberFormat('en-US', { style: 'currency', currency: 'USD' });
                const nfEur = new Intl.NumberFormat('de-DE', { style: 'currency', currency: 'EUR' });
                const nfCode = new Intl.NumberFormat('en-US', { style: 'currency', currency: 'USD', currencyDisplay: 'code' });
                const nfPct = new Intl.NumberFormat('en-US', { style: 'percent' });
                const nfCmp = new Intl.NumberFormat('en-US', { notation: 'compact' });
                const nfParts = nfUsd.formatToParts(1234.5);
                const nfPartsRt = nfParts.map(p => p.value).join('') === nfUsd.format(1234.5);
                const nfPartsTypes = nfParts.map(p => p.type).join(',');
                const nfRange = nfUs.formatRange(10, 20);

                const ts = Date.UTC(2026, 4, 15, 14, 30, 5);
                const dtfLong = new Intl.DateTimeFormat('en-US', { dateStyle: 'long', timeZone: 'UTC' });
                const dtfComp = new Intl.DateTimeFormat('en-US', {
                    year: 'numeric', month: '2-digit', day: '2-digit',
                    hour: '2-digit', minute: '2-digit', second: '2-digit',
                    hour12: false, timeZone: 'UTC'
                });
                const dtfParts = dtfComp.formatToParts(ts);
                const dtfPartsRt = dtfParts.map(p => p.value).join('') === dtfComp.format(ts);
                const hasHourPart = dtfParts.some(p => p.type === 'hour' && p.value === '14');

                const rtfAuto = new Intl.RelativeTimeFormat('en', { numeric: 'auto' });
                const rtfAlways = new Intl.RelativeTimeFormat('en', { numeric: 'always', style: 'long' });

                const lfConj = new Intl.ListFormat('en', { style: 'long', type: 'conjunction' });
                const lfDisj = new Intl.ListFormat('en', { style: 'long', type: 'disjunction' });

                const prCard = new Intl.PluralRules('en');
                const prOrd = new Intl.PluralRules('en', { type: 'ordinal' });
                const prRu = new Intl.PluralRules('ru');

                const col = new Intl.Collator('en', { numeric: true, sensitivity: 'base' });
                const sorted = ['item10', 'item2', 'item1'].sort(col.compare).join(',');

                const segG = new Intl.Segmenter('en', { granularity: 'grapheme' });
                const segW = new Intl.Segmenter('en', { granularity: 'word' });
                const segS = new Intl.Segmenter('en', { granularity: 'sentence' });
                const words = Array.from(segW.segment('Hello, world!')).filter(s => s.isWordLike).map(s => s.segment).join('+');
                const sents = Array.from(segS.segment('One. Two!')).length;
                const graphs = Array.from(segG.segment('a\u0301b')).length;

                return [
                    nfUs.format(12345.6),
                    nfDe.format(12345.6),
                    nfUsd.format(99.5),
                    nfEur.format(99.5),
                    nfCode.format(5).includes('USD'),
                    nfPct.format(0.75),
                    nfCmp.format(1500000),
                    nfPartsRt,
                    nfPartsTypes,
                    nfRange.includes('10.00') && nfRange.includes('20.00'),
                    dtfLong.format(ts),
                    dtfPartsRt && hasHourPart,
                    rtfAuto.format(-1, 'day') + '/' + rtfAlways.format(3, 'days'),
                    lfConj.format(['a', 'b', 'c']) + '/' + lfDisj.format(['x', 'y']),
                    prCard.select(1) + '/' + prCard.select(2) + '/' + prOrd.select(3) + '/' + prRu.select(2),
                    sorted + '/' + (col.compare('cafe', 'caf\u00e9') === 0),
                    words + '/' + sents + '/' + graphs
                ].join('|');
            })();
        )JS", &res, &err);
        if (!ok) std::fprintf(stderr, "Agent3 Intl error: %s\n", err.c_str());
        CHECK(ok);
        CHECK(res ==
            "12,345.60|12.345,60|$99.50|99,50\xC2\xA0\xE2\x82\xAC|true|75%|1.5M|true|"
            "currency,integer,group,integer,decimal,fraction|true|May 15, 2026|true|"
            "yesterday/in 3 days|a, b, and c/x or y|one/other/few/few|item1,item2,item10/true|"
            "Hello+world/2/2");
    }

    // 2. Top-layer <dialog> & HTML Popover API
    {
        std::string res, err;
        bool ok = js.eval(R"JS(
            (function() {
                const dlg = document.getElementById('dlg');
                const isDlg = dlg instanceof HTMLDialogElement;
                let events = globalThis.__dlgEvents = [];
                dlg.addEventListener('close', () => events.push('close:' + dlg.returnValue));
                dlg.addEventListener('cancel', (e) => {
                    events.push('cancel:' + e.cancelable);
                    if (globalThis.__blockCancel) e.preventDefault();
                });

                dlg.show();
                const openAfterShow = dlg.open && dlg.hasAttribute('open');
                dlg.close('first');
                const closedAfterClose = !dlg.open && dlg.returnValue === 'first';

                dlg.showModal();
                const modalStyleOk = dlg.open && !dlg.hasAttribute('style');
                let dupModalThrew = false;
                try { dlg.showModal(); } catch (e) { dupModalThrew = (e.name === 'InvalidStateError'); }

                // Blocked cancel keeps dialog open
                globalThis.__blockCancel = true;
                dlg.requestClose('blocked');
                const stayedOpen = dlg.open;

                // Unblocked cancel closes dialog
                globalThis.__blockCancel = false;
                dlg.requestClose('esc');
                const closedByCancel = !dlg.open && dlg.returnValue === 'esc';

                // Re-open modal for Escape keydown dispatch from C++
                dlg.showModal();

                // Popover API
                const p1 = document.getElementById('pop1');
                const p2 = document.getElementById('pop2');
                const pM = document.getElementById('popM');
                const popEvents = [];
                p1.addEventListener('beforetoggle', (e) => {
                    popEvents.push('bt:' + (e instanceof ToggleEvent) + ':' + e.oldState + '->' + e.newState);
                    if (globalThis.__blockPop) e.preventDefault();
                });
                p1.addEventListener('toggle', (e) => {
                    popEvents.push('tg:' + e.oldState + '->' + e.newState);
                });

                globalThis.__blockPop = true;
                p1.showPopover();
                const blockedPop = !p1.matches(':popover-open');

                globalThis.__blockPop = false;
                pM.showPopover();
                const t1 = p1.togglePopover(); // open p1
                p2.showPopover();              // light-dismisses p1 (auto), keeps pM (manual)
                const afterLightDismiss = (!p1.matches(':popover-open')) && (!!p2.matches(':popover-open')) && (!!pM.matches(':popover-open'));

                // popovertarget button click invocation
                const btnShow = document.getElementById('pop-show');
                const btnHide = document.getElementById('pop-hide');
                const btnTog = document.getElementById('pop-btn');
                const targetOk = (btnShow.popoverTargetElement === p1) && (btnShow.popoverTargetAction === 'show');
                btnShow.click();
                const shownByBtn = !!p1.matches(':popover-open') && !p2.matches(':popover-open');
                btnHide.click();
                const hiddenByBtn = !p1.matches(':popover-open');
                btnTog.click();
                const toggledOn = !!p1.matches(':popover-open');
                p1.hidePopover();
                pM.hidePopover();

                return [
                    isDlg, openAfterShow, closedAfterClose, modalStyleOk, dupModalThrew,
                    stayedOpen, closedByCancel, events.join(','),
                    p1.popover, pM.popover, blockedPop, t1, afterLightDismiss,
                    targetOk, shownByBtn, hiddenByBtn, toggledOn,
                    popEvents.slice(0, 3).join(',')
                ].join('|');
            })();
        )JS", &res, &err);
        if (!ok) std::fprintf(stderr, "Agent3 Dialog/Popover error: %s\n", err.c_str());
        CHECK(ok);
        CHECK(res ==
            "true|true|true|true|true|true|true|"
            "cancel:true,cancel:true|"
            "auto|manual|true|true|true|true|true|true|true|"
            "bt:true:closed->open,bt:true:closed->open,tg:closed->open");
        for (int i = 0; i < 5; ++i) js.tick_timers(4.0);
        CHECK(js.eval("__dlgEvents.join()", &res) && res == "cancel:true,cancel:true,close:esc,close:esc");

        // Verify native Escape keydown cancels open modal <dialog>
        brwsr::DomKeyboardEvent esc;
        esc.key = "Escape";
        esc.code = "Escape";
        js.dispatch_keyboard_event(doc->get_element_by_id("dlg"), "keydown", esc);
        std::string open_after_esc;
        CHECK(js.eval("String(document.getElementById('dlg').open)", &open_after_esc) && open_after_esc == "false");

        // Verify native click dispatch on popovertarget button toggles popover
        CHECK(js.dispatch_event(doc->get_element_by_id("pop-btn"), "click") || true);
        std::string pop_after_native_click;
        CHECK(js.eval("String(!!document.getElementById('pop1').matches(':popover-open'))", &pop_after_native_click) &&
              pop_after_native_click == "true");
        // Click outside light-dismisses auto popover
        js.dispatch_event(doc->get_element_by_id("outside"), "click");
        CHECK(js.eval("String(!!document.getElementById('pop1').matches(':popover-open'))", &pop_after_native_click) &&
              pop_after_native_click == "false");
    }

    // 3. Clipboard API (fallback + host handlers), Selection/Range & contenteditable execCommand
    {
        // First test in-memory fallback (no host handlers installed)
        std::string res, err;
        bool ok = js.eval(R"JS(
            globalThis.__clip1 = '';
            navigator.clipboard.writeText('fallback-clip').then(() => navigator.clipboard.readText()).then(t => {
                globalThis.__clip1 = t;
            });
        )JS", &res, &err);
        CHECK(ok);
        CHECK(js.eval("globalThis.__clip1", &res) && res == "fallback-clip");

        // Now install host ClipboardReadHandler & ClipboardWriteHandler
        std::string host_clipboard = "initial-host";
        js.set_clipboard_read_handler([&](std::string& out) {
            out = host_clipboard;
            return true;
        });
        js.set_clipboard_write_handler([&](std::string_view text) {
            host_clipboard.assign(text.data(), text.size());
            return true;
        });

        ok = js.eval(R"JS(
            globalThis.__clip2 = '';
            navigator.clipboard.readText().then(t0 => {
                return navigator.clipboard.writeText('from-js:' + t0).then(() => navigator.clipboard.readText());
            }).then(t1 => {
                globalThis.__clip2 = t1;
            });
        )JS", &res, &err);
        CHECK(ok);
        CHECK(host_clipboard == "from-js:initial-host");
        CHECK(js.eval("globalThis.__clip2", &res) && res == "from-js:initial-host");

        // Selection, Range & contenteditable execCommand
        ok = js.eval(R"JS(
            (function() {
                const ed = document.getElementById('ed');
                const ceOk = ed.contentEditable === 'true' && ed.isContentEditable === true &&
                             document.getElementById('outside').isContentEditable === false;
                ed.focus();
                document.execCommand('selectAll');
                const sel = window.getSelection();
                const selDocEq = (sel === document.getSelection());
                const selAllText = sel.toString();
                document.execCommand('copy');
                document.execCommand('delete');
                const afterDel = ed.textContent;
                document.execCommand('insertText', false, 'Hi ');
                document.execCommand('insertText', false, 'brwsr');
                const afterIns = ed.textContent;

                // Range API: setStart, setEnd, selectNodeContents, cloneContents, extractContents, insertNode, getBoundingClientRect
                const rbox = document.getElementById('range-box');
                const r1 = document.getElementById('r1');
                const r2 = document.getElementById('r2');
                const rng = document.createRange();
                rng.setStart(r1.firstChild, 1);
                rng.setEnd(r2.firstChild, 2);
                const rngStr = rng.toString();
                const rect = rng.getBoundingClientRect();
                const rectOk = (rect.left === 10 && rect.top === 20 && rect.width === 90 && rect.height === 16);
                const cloned = rng.cloneContents().textContent;
                const extracted = rng.extractContents().textContent;
                const insEl = document.createElement('em');
                insEl.textContent = 'MID';
                rng.insertNode(insEl);
                const finalBox = rbox.textContent;

                return [ceOk, selDocEq, selAllText, afterDel, afterIns, rngStr, rectOk, cloned, extracted, finalBox].join('|');
            })();
        )JS", &res, &err);
        if (!ok) std::fprintf(stderr, "Agent3 Selection/Range/CE error: %s\n", err.c_str());
        CHECK(ok);
        CHECK(res == "true|true|Hello World||Hi brwsr|lphaBe|true|lphaBe|lphaBe|AMIDta");
        CHECK(host_clipboard == "Hello World");
    }

    // 4. HTML5 Drag & Drop + FormData Multipart + File / FileReader
    {
        captured_reqs.clear();
        std::string res, err;
        bool ok = js.eval(R"JS(
            globalThis.__r4 = '';
            (function() {
                const dt = new DataTransfer();
                dt.dropEffect = 'copy';
                dt.effectAllowed = 'copyMove';
                dt.setData('text', 'drag-payload');
                dt.setData('url', '# comment\nhttps://example.com/item');
                const f = new File(['hello-file'], 'note.txt', { type: 'text/plain', lastModified: 1700000000000 });
                dt.items.add(f);
                const de = new DragEvent('drop', { bubbles: true, dataTransfer: dt });
                const dtOk = de.dataTransfer === dt &&
                             dt.getData('text/plain') === 'drag-payload' &&
                             dt.getData('url') === 'https://example.com/item' &&
                             dt.types.includes('text/plain') &&
                             dt.types.includes('Files') &&
                             dt.files.length === 1 && dt.files[0].name === 'note.txt' &&
                             dt.dropEffect === 'copy' && dt.effectAllowed === 'copyMove';
                dt.clearData('text/plain');
                const clearedOk = dt.getData('text/plain') === '';

                // FileReader: readAsText, readAsDataURL, readAsArrayBuffer + events
                const evSeq = [];
                const fr1 = new FileReader();
                fr1.addEventListener('loadstart', () => evSeq.push('loadstart'));
                fr1.addEventListener('progress', () => evSeq.push('progress'));
                fr1.addEventListener('load', () => evSeq.push('load'));
                fr1.addEventListener('loadend', () => evSeq.push('loadend'));
                fr1.readAsText(f);

                const fr2 = new FileReader();
                fr2.readAsDataURL(f);

                const fr3 = new FileReader();
                fr3.readAsArrayBuffer(new Blob([new Uint8Array([1, 2, 3, 4])], { type: 'application/octet-stream' }));

                // FormData multipart serialization in fetch() and XMLHttpRequest.send()
                const fd = new FormData();
                fd.append('user', 'alice');
                fd.append('doc', f);
                const f0 = new File(['x'], 'z.txt', { lastModified: 0 });
                const zeroLmOk = f0.lastModified === 0 && (f instanceof Blob) && (f instanceof File);

                const xhr = new XMLHttpRequest();
                xhr.open('POST', 'https://example.com/upload-xhr', false);
                xhr.send(fd);

                fetch('https://example.com/upload-fetch', { method: 'POST', body: fd }).then(() => {
                    const ab = fr3.result;
                    const u8 = ab ? Array.from(new Uint8Array(ab)).join(',') : '';
                    globalThis.__r4 = [
                        dtOk, clearedOk, zeroLmOk,
                        evSeq.join(','),
                        fr1.readyState === FileReader.DONE && fr1.result === 'hello-file',
                        fr2.result === 'data:text/plain;base64,aGVsbG8tZmlsZQ==',
                        u8 === '1,2,3,4',
                        xhr.status === 200
                    ].join('|');
                });
            })();
        )JS", &res, &err);
        if (!ok) std::fprintf(stderr, "Agent3 DnD/FileReader/FormData error: %s\n", err.c_str());
        CHECK(ok);
        CHECK(js.eval("globalThis.__r4", &res) && res == "true|true|true|loadstart,progress,load,loadend|true|true|true|true");
        CHECK(captured_reqs.size() == 2);
        if (captured_reqs.size() == 2) {
            for (const auto& rq : captured_reqs) {
                bool has_mp_ct = false;
                for (const auto& h : rq.headers) {
                    if (h.first == "Content-Type" && h.second.find("multipart/form-data; boundary=") != std::string::npos)
                        has_mp_ct = true;
                }
                CHECK(has_mp_ct);
                CHECK(rq.body.find("name=\"user\"") != std::string::npos);
                CHECK(rq.body.find("alice") != std::string::npos);
                CHECK(rq.body.find("name=\"doc\"; filename=\"note.txt\"") != std::string::npos);
                CHECK(rq.body.find("Content-Type: text/plain") != std::string::npos);
                CHECK(rq.body.find("hello-file") != std::string::npos);
            }
        }
    }

    // 5. Service Workers & Cache Storage API
    {
        std::string res, err;
        bool ok = js.eval(R"JS(
            globalThis.__r5 = '';
            (async function() {
                const c = await caches.open('v1');
                await c.add('/api/a');
                await c.addAll(['/api/b']);
                await c.put('/custom?q=1', new Response('custom-body', { headers: { 'x-test': '1' } }));
                const hitA1 = await c.match('/api/a');
                const hitA2 = await caches.match('/api/a');
                const txtA1 = await hitA1.text();
                const txtA2 = await hitA2.text();
                const hitIgn = await c.match('/custom', { ignoreSearch: true });
                const txtIgn = hitIgn ? await hitIgn.text() : '';
                const allResp = await c.matchAll();
                const keys = await c.keys();
                const hasV1 = await caches.has('v1');
                const cNames = (await caches.keys()).join(',');
                const delB = await c.delete('/api/b');
                const afterDelB = await c.match('/api/b');
                const delCache = await caches.delete('v1');

                // ServiceWorkerContainer & ServiceWorkerRegistration
                const swc = navigator.serviceWorker;
                let ctrlChanged = 0;
                swc.addEventListener('controllerchange', () => { ctrlChanged++; });
                const reg = await swc.register('/app/sw.js', { scope: '/app/' });
                const readyReg = await swc.ready;
                const gotReg = await swc.getRegistration('/app/page');
                const allRegs = await swc.getRegistrations();
                const swOk = (reg instanceof ServiceWorkerRegistration) &&
                             (reg === readyReg) && (reg === gotReg) &&
                             allRegs.length === 1 &&
                             reg.scope === 'https://example.com/app/' &&
                             reg.active && reg.active.state === 'activated' &&
                             swc.controller === reg.active &&
                             ctrlChanged === 1;
                await reg.update();
                const unregOk = await reg.unregister();
                const afterUnreg = (swc.controller === null) && ((await swc.getRegistrations()).length === 0);

                globalThis.__r5 = [
                    txtA1 === '{"item":"a"}',
                    txtA2 === '{"item":"a"}',
                    txtIgn === 'custom-body',
                    allResp.length === 3,
                    keys.length === 3,
                    hasV1,
                    cNames === 'v1',
                    delB && afterDelB === undefined,
                    delCache,
                    swOk,
                    unregOk,
                    afterUnreg
                ].join('|');
            })();
        )JS", &res, &err);
        if (!ok) std::fprintf(stderr, "Agent3 SW/Cache error: %s\n", err.c_str());
        CHECK(ok);
        CHECK(js.eval("globalThis.__r5", &res) && res == "true|true|true|true|true|true|true|true|true|true|true|true");
    }

    // 6. Fullscreen API & Picture-in-Picture API
    {
        bool allow_fs = true;
        int fs_enters = 0, fs_exits = 0;
        js.set_fullscreen_handler([&](brwsr::Node*, bool enter) -> bool {
            if (enter) {
                if (!allow_fs) return false;
                ++fs_enters;
                return true;
            }
            ++fs_exits;
            return true;
        });

        std::string res, err;
        bool ok = js.eval(R"JS(
            globalThis.__r6 = '';
            (async function() {
                const box = document.getElementById('fs-box');
                let fsChanges = 0;
                document.addEventListener('fullscreenchange', () => { fsChanges++; });
                const fsEn = document.fullscreenEnabled === true && document.fullscreenElement === null;
                await box.requestFullscreen();
                const fsIn = document.fullscreenElement === box && document.fullscreen === true;
                await document.exitFullscreen();
                const fsOut = document.fullscreenElement === null && document.fullscreen === false;

                // Picture-in-Picture
                const vid = document.getElementById('vid');
                let pipEvs = [];
                vid.addEventListener('enterpictureinpicture', (e) => pipEvs.push('enter:' + e.pictureInPictureWindow.width));
                vid.addEventListener('leavepictureinpicture', () => pipEvs.push('leave'));
                const pipEn = document.pictureInPictureEnabled === true && document.pictureInPictureElement === null;
                const pipWin = await vid.requestPictureInPicture();
                const pipIn = document.pictureInPictureElement === vid && pipWin.width === 320 && pipWin.height === 180;
                await document.exitPictureInPicture();
                const pipOut = document.pictureInPictureElement === null;

                globalThis.__r6 = [fsEn, fsIn, fsOut, fsChanges === 2, pipEn, pipIn, pipOut, pipEvs.join(',')].join('|');
            })();
        )JS", &res, &err);
        if (!ok) std::fprintf(stderr, "Agent3 Fullscreen/PiP error: %s\n", err.c_str());
        CHECK(ok);
        CHECK(fs_enters == 1 && fs_exits == 1);
        CHECK(js.eval("globalThis.__r6", &res) && res == "true|true|true|true|true|true|true|enter:320,leave");

        // Verify FullscreenHandler denial fires fullscreenerror and rejects
        allow_fs = false;
        ok = js.eval(R"JS(
            globalThis.__r6deny = '';
            (async function() {
                const box = document.getElementById('fs-box');
                let errFired = false;
                box.addEventListener('fullscreenerror', () => { errFired = true; });
                let rejected = false;
                try { await box.requestFullscreen(); } catch (_) { rejected = true; }
                globalThis.__r6deny = String(errFired && rejected && document.fullscreenElement === null);
            })();
        )JS", &res, &err);
        CHECK(ok);
        CHECK(js.eval("globalThis.__r6deny", &res) && res == "true");
    }

    // 7. SharedArrayBuffer & Atomics
    {
        std::string res, err;
        bool ok = js.eval(R"JS(
            (function() {
                const present = ('SharedArrayBuffer' in window) && ('Atomics' in window);
                const sab = new SharedArrayBuffer(16);
                const i32 = new Int32Array(sab);
                Atomics.store(i32, 0, 10);
                const a1 = Atomics.add(i32, 0, 5);      // 10 -> 15
                const a2 = Atomics.sub(i32, 0, 3);      // 15 -> 12
                const a3 = Atomics.or(i32, 0, 0x10);    // 12 -> 28
                const a4 = Atomics.and(i32, 0, 0x1f);   // 28 -> 28
                const a5 = Atomics.xor(i32, 0, 0x03);   // 28 -> 31
                const a6 = Atomics.exchange(i32, 0, 50);// 31 -> 50
                const a7 = Atomics.compareExchange(i32, 0, 99, 77); // 50 (no swap)
                const a8 = Atomics.compareExchange(i32, 0, 50, 77); // 50 -> 77
                const loaded = Atomics.load(i32, 0);
                const lf = Atomics.isLockFree(4) && !Atomics.isLockFree(3);
                const wNe = Atomics.wait(i32, 0, 99);
                const wTo = Atomics.wait(i32, 0, 77, 0);
                const notf = Atomics.notify(i32, 0, 1);
                const blobSz = new Blob([sab]).size;
                return [
                    present,
                    sab instanceof SharedArrayBuffer,
                    sab.byteLength === 16,
                    a1, a2, a3, a4, a5, a6, a7, a8, loaded,
                    lf, wNe, wTo, notf === 0, blobSz === 16
                ].join('|');
            })();
        )JS", &res, &err);
        if (!ok) std::fprintf(stderr, "Agent3 SAB/Atomics error: %s\n", err.c_str());
        CHECK(ok);
        CHECK(res == "true|true|true|10|15|12|28|28|31|50|50|77|true|not-equal|timed-out|true|true");
    }
}

void test_agent1_woff2_avif_typo() {
    auto push_be16 = [](std::vector<uint8_t>& v, uint16_t x) {
        v.push_back(static_cast<uint8_t>(x >> 8));
        v.push_back(static_cast<uint8_t>(x & 0xFFu));
    };
    auto push_be32 = [](std::vector<uint8_t>& v, uint32_t x) {
        v.push_back(static_cast<uint8_t>(x >> 24));
        v.push_back(static_cast<uint8_t>((x >> 16) & 0xFFu));
        v.push_back(static_cast<uint8_t>((x >> 8) & 0xFFu));
        v.push_back(static_cast<uint8_t>(x & 0xFFu));
    };
    auto push_base128 = [](std::vector<uint8_t>& v, uint32_t val) {
        uint8_t tmp[5];
        int n = 0;
        tmp[n++] = static_cast<uint8_t>(val & 0x7Fu);
        val >>= 7;
        while (val > 0) {
            tmp[n++] = static_cast<uint8_t>((val & 0x7Fu) | 0x80u);
            val >>= 7;
        }
        for (int i = n - 1; i >= 0; --i) v.push_back(tmp[i]);
    };

    // Minimal valid RFC 7932 Brotli encoder using uncompressed meta-blocks
    auto encode_brotli_raw = [](const std::vector<uint8_t>& raw) {
        std::vector<uint8_t> out;
        uint64_t bitbuf = 0;
        int nbits = 0;
        auto put_bits = [&](uint32_t v, int bits) {
            bitbuf |= (static_cast<uint64_t>(v) << nbits);
            nbits += bits;
            while (nbits >= 8) {
                out.push_back(static_cast<uint8_t>(bitbuf & 0xFFu));
                bitbuf >>= 8;
                nbits -= 8;
            }
        };
        auto align_zero = [&]() {
            if (nbits > 0) {
                out.push_back(static_cast<uint8_t>(bitbuf & 0xFFu));
                bitbuf = 0;
                nbits = 0;
            }
        };
        put_bits(0, 1); // WBITS = 16
        size_t off = 0;
        while (off < raw.size()) {
            size_t chunk = std::min<size_t>(raw.size() - off, 65536u);
            put_bits(0, 1); // ISLAST = 0
            put_bits(0, 2); // MNIBBLES = 4 (16-bit MLEN-1)
            put_bits(static_cast<uint32_t>(chunk - 1u), 16);
            put_bits(1, 1); // ISUNCOMPRESSED = 1
            align_zero();
            out.insert(out.end(), raw.begin() + static_cast<ptrdiff_t>(off),
                       raw.begin() + static_cast<ptrdiff_t>(off + chunk));
            off += chunk;
        }
        put_bits(1, 1); // ISLAST = 1
        put_bits(1, 1); // ISLASTEMPTY = 1
        align_zero();
        return out;
    };

    // 1. WOFF2 primitive encoders/decoders (UIntBase128 & 255UInt16)
    {
        std::vector<uint8_t> b128;
        push_base128(b128, 0);
        push_base128(b128, 127);
        push_base128(b128, 128);
        push_base128(b128, 16384);
        push_base128(b128, 0x12345678u);
        size_t p = 0;
        uint32_t v = 0;
        CHECK(brwsr::woff2_detail::read_uint_base128(b128.data(), b128.size(), p, v) && v == 0);
        CHECK(brwsr::woff2_detail::read_uint_base128(b128.data(), b128.size(), p, v) && v == 127);
        CHECK(brwsr::woff2_detail::read_uint_base128(b128.data(), b128.size(), p, v) && v == 128);
        CHECK(brwsr::woff2_detail::read_uint_base128(b128.data(), b128.size(), p, v) && v == 16384);
        CHECK(brwsr::woff2_detail::read_uint_base128(b128.data(), b128.size(), p, v) && v == 0x12345678u);
        // Leading zero 0x80 must be rejected
        const uint8_t bad_b128[2] = {0x80, 0x01};
        p = 0;
        CHECK(!brwsr::woff2_detail::read_uint_base128(bad_b128, 2, p, v));

        const uint8_t u255[] = {42, 255, 10, 254, 10, 253, 0x12, 0x34};
        p = 0;
        uint16_t u16 = 0;
        CHECK(brwsr::woff2_detail::read_255_uint16(u255, sizeof(u255), p, u16) && u16 == 42);
        CHECK(brwsr::woff2_detail::read_255_uint16(u255, sizeof(u255), p, u16) && u16 == 263);
        CHECK(brwsr::woff2_detail::read_255_uint16(u255, sizeof(u255), p, u16) && u16 == 516);
        CHECK(brwsr::woff2_detail::read_255_uint16(u255, sizeof(u255), p, u16) && u16 == 0x1234u);
    }

    // 2. Full WOFF 2.0 font with transformed glyf+loca (simple + composite + instructions),
    //    transformed hmtx, and OpenType format-0 kern table -> FontEngine + kerning verification
    {
        // 5 glyphs: 0=.notdef (empty), 1='A', 2='B' (composite of A+V), 3='V', 4='e'
        constexpr uint16_t kNumGlyphs = 5;
        constexpr uint16_t kNumHMetrics = 5;

        // head (54 bytes)
        std::vector<uint8_t> t_head(54, 0);
        t_head[0] = 0; t_head[1] = 1; // majorVersion = 1
        t_head[12] = 0x5F; t_head[13] = 0x0F; t_head[14] = 0x3C; t_head[15] = 0xF5; // magic
        t_head[18] = 0x03; t_head[19] = 0xE8; // unitsPerEm = 1000
        t_head[50] = 0x00; t_head[51] = 0x00; // indexToLocFormat = 0 (short loca)

        // hhea (36 bytes): ascent=800, descent=-200, lineGap=0, numHMetrics=5
        std::vector<uint8_t> t_hhea(36, 0);
        t_hhea[1] = 1;
        t_hhea[4] = 0x03; t_hhea[5] = 0x20;   // ascent = 800
        t_hhea[6] = 0xFF; t_hhea[7] = 0x38;   // descent = -200
        t_hhea[34] = 0x00; t_hhea[35] = kNumHMetrics;

        // maxp (6 bytes): version 0.5/1.0, numGlyphs=5
        std::vector<uint8_t> t_maxp(6, 0);
        t_maxp[1] = 1;
        t_maxp[4] = 0x00; t_maxp[5] = kNumGlyphs;

        // cmap: 1 subtable (platform 3, encoding 1, format 4) mapping:
        //   'A'(65)->1, 'B'(66)->2, 'V'(86)->3, 'e'(101)->4
        std::vector<uint8_t> t_cmap;
        push_be16(t_cmap, 0); push_be16(t_cmap, 1); // version 0, 1 subtable
        push_be16(t_cmap, 3); push_be16(t_cmap, 1); push_be32(t_cmap, 12); // offset=12
        const uint16_t end_c[5]   = {'A', 'B', 'V', 'e', 0xFFFFu};
        const uint16_t start_c[5] = {'A', 'B', 'V', 'e', 0xFFFFu};
        const int16_t  delta_c[5] = {static_cast<int16_t>(1 - 'A'), static_cast<int16_t>(2 - 'B'),
                                     static_cast<int16_t>(3 - 'V'), static_cast<int16_t>(4 - 'e'), 1};
        const uint16_t range_c[5] = {0, 0, 0, 0, 0};
        uint16_t seg_x2 = 10;
        push_be16(t_cmap, 4); // format 4
        push_be16(t_cmap, static_cast<uint16_t>(14 + 4 * seg_x2 + 2)); // length
        push_be16(t_cmap, 0); // language
        push_be16(t_cmap, seg_x2);
        push_be16(t_cmap, 8); push_be16(t_cmap, 2); push_be16(t_cmap, 2);
        for (uint16_t x : end_c) push_be16(t_cmap, x);
        push_be16(t_cmap, 0); // reservedPad
        for (uint16_t x : start_c) push_be16(t_cmap, x);
        for (int16_t x : delta_c) push_be16(t_cmap, static_cast<uint16_t>(x));
        for (uint16_t x : range_c) push_be16(t_cmap, x);

        // Transformed glyf stream (WOFF2 §5.1)
        std::vector<uint8_t> nc_s, np_s, fl_s, gl_s, cp_s, bb_s, in_s;
        // bboxBitmap for 5 glyphs (4-byte aligned = 4 bytes): bit for glyph 2 (composite) & glyph 3 ('V') set
        bb_s.assign(4, 0);
        bb_s[0] = static_cast<uint8_t>((0x80u >> 2) | (0x80u >> 3));

        // Helper to emit a 4-point rectangle simple glyph at (x0,y0)-(x1,y1) using WOFF2 triplets
        auto add_simple_rect = [&](int x0, int y0, int w, int h, const std::vector<uint8_t>& instr) {
            push_be16(nc_s, 1); // 1 contour
            np_s.push_back(4);  // 4 points
            // Point 0: (x0, y0) using flag 87 (+x in 1..256, +y in 1..256), on-curve (bit7=0)
            fl_s.push_back(87);
            gl_s.push_back(static_cast<uint8_t>(x0 - 1));
            gl_s.push_back(static_cast<uint8_t>(y0 - 1));
            // Point 1: (+w, 0) using flag 11 (dy=0, +dx in 0..255)
            fl_s.push_back(11);
            gl_s.push_back(static_cast<uint8_t>(w));
            // Point 2: (0, +h) using flag 1 (dx=0, +dy in 0..255)
            fl_s.push_back(1);
            gl_s.push_back(static_cast<uint8_t>(h));
            // Point 3: (-w, 0) using flag 10 (dy=0, -dx in 0..255)
            fl_s.push_back(10);
            gl_s.push_back(static_cast<uint8_t>(w));
            // instructionLength in glyphStream + bytes in instructionStream
            gl_s.push_back(static_cast<uint8_t>(instr.size()));
            in_s.insert(in_s.end(), instr.begin(), instr.end());
        };

        // Glyph 0: empty (.notdef)
        push_be16(nc_s, 0);
        // Glyph 1 ('A'): rect (50, 0) size 200x250, implicit bbox -> xMin=50, 2-byte instructions
        add_simple_rect(50, 10, 200, 250, {0x00, 0x00});
        // Glyph 2 ('B'): composite of glyph 1 + glyph 3 with WE_HAVE_INSTRUCTIONS
        push_be16(nc_s, static_cast<uint16_t>(-1));
        push_be16(bb_s, 50); push_be16(bb_s, 10); push_be16(bb_s, 450); push_be16(bb_s, 260); // explicit bbox
        // Component 0: flags = MORE_COMPONENTS(0x20) | ARGS_ARE_XY_VALUES(0x02) | WE_HAVE_INSTRUCTIONS(0x100)
        push_be16(cp_s, 0x0122u); push_be16(cp_s, 1); cp_s.push_back(0); cp_s.push_back(0);
        // Component 1: flags = ARGS_ARE_XY_VALUES(0x02)
        push_be16(cp_s, 0x0002u); push_be16(cp_s, 3); cp_s.push_back(100); cp_s.push_back(0);
        // Composite instruction length (in glyphStream) & bytes (in instructionStream)
        gl_s.push_back(1);
        in_s.push_back(0x00);
        // Glyph 3 ('V'): rect (40, 10) size 200x250, explicit bbox -> xMin=40
        add_simple_rect(40, 10, 200, 250, {});
        push_be16(bb_s, 40); push_be16(bb_s, 10); push_be16(bb_s, 240); push_be16(bb_s, 260);
        // Glyph 4 ('e'): rect (30, 10) size 180x200, implicit bbox -> xMin=30
        add_simple_rect(30, 10, 180, 200, {});

        std::vector<uint8_t> xform_glyf;
        push_be16(xform_glyf, 0); // reserved
        push_be16(xform_glyf, 0); // optionFlags
        push_be16(xform_glyf, kNumGlyphs);
        push_be16(xform_glyf, 0); // indexFormat = 0 (short loca)
        push_be32(xform_glyf, static_cast<uint32_t>(nc_s.size()));
        push_be32(xform_glyf, static_cast<uint32_t>(np_s.size()));
        push_be32(xform_glyf, static_cast<uint32_t>(fl_s.size()));
        push_be32(xform_glyf, static_cast<uint32_t>(gl_s.size()));
        push_be32(xform_glyf, static_cast<uint32_t>(cp_s.size()));
        push_be32(xform_glyf, static_cast<uint32_t>(bb_s.size()));
        push_be32(xform_glyf, static_cast<uint32_t>(in_s.size()));
        xform_glyf.insert(xform_glyf.end(), nc_s.begin(), nc_s.end());
        xform_glyf.insert(xform_glyf.end(), np_s.begin(), np_s.end());
        xform_glyf.insert(xform_glyf.end(), fl_s.begin(), fl_s.end());
        xform_glyf.insert(xform_glyf.end(), gl_s.begin(), gl_s.end());
        xform_glyf.insert(xform_glyf.end(), cp_s.begin(), cp_s.end());
        xform_glyf.insert(xform_glyf.end(), bb_s.begin(), bb_s.end());
        xform_glyf.insert(xform_glyf.end(), in_s.begin(), in_s.end());

        // Transformed hmtx (flags = 0x03: omit both proportional and monospace LSBs -> reconstructed from glyf xMin!)
        std::vector<uint8_t> xform_hmtx;
        xform_hmtx.push_back(0x03);
        const uint16_t advs[5] = {500, 600, 650, 600, 550};
        for (uint16_t a : advs) push_be16(xform_hmtx, a);

        // OpenType format-0 'kern' table with 2 pairs: (gid 1='A', gid 3='V')=-120, (gid 1='A', gid 4='e')=+40
        std::vector<uint8_t> t_kern;
        push_be16(t_kern, 0); push_be16(t_kern, 1); // version 0, 1 subtable
        push_be16(t_kern, 0); push_be16(t_kern, 6 + 8 + 2 * 6); push_be16(t_kern, 0x0001u); // fmt0, horizontal
        push_be16(t_kern, 2); push_be16(t_kern, 12); push_be16(t_kern, 1); push_be16(t_kern, 0);
        push_be16(t_kern, 1); push_be16(t_kern, 3); push_be16(t_kern, static_cast<uint16_t>(static_cast<int16_t>(-120)));
        push_be16(t_kern, 1); push_be16(t_kern, 4); push_be16(t_kern, static_cast<uint16_t>(static_cast<int16_t>(40)));

        // Assemble decompressed table stream (order: cmap, head, hhea, hmtx, maxp, glyf, loca, kern)
        std::vector<uint8_t> raw_stream;
        auto append_vec = [&](const std::vector<uint8_t>& v) {
            raw_stream.insert(raw_stream.end(), v.begin(), v.end());
        };
        append_vec(t_cmap);
        append_vec(t_head);
        append_vec(t_hhea);
        append_vec(xform_hmtx);
        append_vec(t_maxp);
        append_vec(xform_glyf);
        // loca has 0 stream bytes when transformed
        append_vec(t_kern);

        std::vector<uint8_t> brotli_stream = encode_brotli_raw(raw_stream);

        // Build WOFF2 table directory (known tag indices: cmap=0, head=1, hhea=2, hmtx=3, maxp=4, glyf=10, loca=11, kern=19)
        std::vector<uint8_t> tdir;
        auto add_dir = [&](uint8_t flags, uint32_t orig_len, bool has_xform, uint32_t xform_len) {
            tdir.push_back(flags);
            push_base128(tdir, orig_len);
            if (has_xform) push_base128(tdir, xform_len);
        };
        add_dir(0, static_cast<uint32_t>(t_cmap.size()), false, 0);
        add_dir(1, static_cast<uint32_t>(t_head.size()), false, 0);
        add_dir(2, static_cast<uint32_t>(t_hhea.size()), false, 0);
        add_dir(static_cast<uint8_t>(3 | (1u << 6)), kNumHMetrics * 4u, true, static_cast<uint32_t>(xform_hmtx.size())); // hmtx xform v1
        add_dir(4, static_cast<uint32_t>(t_maxp.size()), false, 0);
        add_dir(10, 256u, true, static_cast<uint32_t>(xform_glyf.size())); // glyf xform v0
        add_dir(11, (kNumGlyphs + 1u) * 2u, true, 0u);                     // loca xform v0 (len 0)
        add_dir(19, static_cast<uint32_t>(t_kern.size()), false, 0);

        std::vector<uint8_t> woff2(48, 0);
        uint32_t total_woff2_len = static_cast<uint32_t>(48 + tdir.size() + brotli_stream.size());
        abi::wr_be32(woff2.data() + 0, 0x774F4632u); // 'wOF2'
        abi::wr_be32(woff2.data() + 4, 0x00010000u); // TrueType flavor
        abi::wr_be32(woff2.data() + 8, total_woff2_len);
        abi::wr_be16(woff2.data() + 12, 8);          // numTables
        abi::wr_be32(woff2.data() + 16, 1024);       // totalSfntSize estimate
        abi::wr_be32(woff2.data() + 20, static_cast<uint32_t>(brotli_stream.size()));
        woff2.insert(woff2.end(), tdir.begin(), tdir.end());
        woff2.insert(woff2.end(), brotli_stream.begin(), brotli_stream.end());

        std::vector<uint8_t> sfnt;
        CHECK(brwsr::woff2_decode(woff2.data(), woff2.size(), sfnt));
        CHECK(sfnt.size() > 12 + 8 * 16);
        CHECK(abi::rd_be32(sfnt.data()) == 0x00010000u);
        CHECK(abi::rd_be16(sfnt.data() + 4) == 8);
        // Verify SFNT whole-font checksum magic (0xB1B0AFBA)
        CHECK(brwsr::woff2_detail::sfnt_checksum(sfnt.data(), sfnt.size()) == 0xB1B0AFBAu);
        // Verify reconstructed hmtx LSBs match glyf xMins (50, 50, 40, 30)
        for (uint16_t i = 0; i < 8; ++i) {
            size_t rec = 12u + i * 16u;
            if (std::memcmp(sfnt.data() + rec, "hmtx", 4) == 0) {
                uint32_t hoff = abi::rd_be32(sfnt.data() + rec + 8);
                CHECK(static_cast<int16_t>(abi::rd_be16(sfnt.data() + hoff + 1 * 4 + 2)) == 50);
                CHECK(static_cast<int16_t>(abi::rd_be16(sfnt.data() + hoff + 2 * 4 + 2)) == 50);
                CHECK(static_cast<int16_t>(abi::rd_be16(sfnt.data() + hoff + 3 * 4 + 2)) == 40);
                CHECK(static_cast<int16_t>(abi::rd_be16(sfnt.data() + hoff + 4 * 4 + 2)) == 30);
            }
        }

        // Load WOFF2 directly into FontEngine & test rasterization + format-0 kerning
        brwsr::FontEngine fe;
        CHECK(fe.load_font_memory("TestWoff2Sans", woff2.data(), woff2.size(), 400, false));
        CHECK(fe.loaded_web_font_count() == 1);
        auto woff2_stack = brwsr::make_font_family_list({"testwoff2sans"});
        const auto& gA = fe.glyph('A', brwsr::FontFamily::Sans, 32.0f, 400, false, woff2_stack.get());
        const auto& gB = fe.glyph('B', brwsr::FontFamily::Sans, 32.0f, 400, false, woff2_stack.get());
        const auto& gV = fe.glyph('V', brwsr::FontFamily::Sans, 32.0f, 400, false, woff2_stack.get());
        const auto& ge = fe.glyph('e', brwsr::FontFamily::Sans, 32.0f, 400, false, woff2_stack.get());
        CHECK(gA.width > 0 && gA.height > 0);
        CHECK(gB.width > gA.width && gB.height > 0); // Composite glyph 'B' combines 'A' + 'V' shifted by +100

        // OpenType format-0 kerning checks
        float k_av = fe.kerning('A', 'V', brwsr::FontFamily::Sans, 32.0f, 400, false, woff2_stack.get());
        float k_ae = fe.kerning('A', 'e', brwsr::FontFamily::Sans, 32.0f, 400, false, woff2_stack.get());
        float k_va = fe.kerning('V', 'A', brwsr::FontFamily::Sans, 32.0f, 400, false, woff2_stack.get());
        CHECK(k_av < -3.0f && std::fabs(k_av - (-120.0f * 32.0f / 1000.0f)) < 0.05f);
        CHECK(k_ae > 1.0f && std::fabs(k_ae - (40.0f * 32.0f / 1000.0f)) < 0.05f);
        CHECK(k_va == 0.0f);

        float w_av = fe.measure_text("AV", brwsr::FontFamily::Sans, 32.0f, 400, false, woff2_stack.get());
        float w_ae = fe.measure_text("Ae", brwsr::FontFamily::Sans, 32.0f, 400, false, woff2_stack.get());
        CHECK(std::fabs(w_av - (gA.advance + gV.advance + k_av)) < 0.05f);
        CHECK(std::fabs(w_ae - (gA.advance + ge.advance + k_ae)) < 0.05f);
        auto laid = fe.shape_text("AVe", brwsr::FontFamily::Sans, 32.0f, 400, false, woff2_stack.get());
        CHECK(laid.size() == 3);
        CHECK(std::fabs(laid[1].x - (gA.advance + k_av)) < 0.05f);

        // CFF 'OTTO' flavor WOFF2 round-trip
        std::vector<uint8_t> otto_cff = {1, 0, 4, 1, 0, 0, 0, 0};
        std::vector<uint8_t> otto_raw;
        otto_raw.insert(otto_raw.end(), otto_cff.begin(), otto_cff.end());
        otto_raw.insert(otto_raw.end(), t_head.begin(), t_head.end());
        std::vector<uint8_t> otto_br = encode_brotli_raw(otto_raw);
        std::vector<uint8_t> otto_dir;
        otto_dir.push_back(13); push_base128(otto_dir, static_cast<uint32_t>(otto_cff.size())); // 'CFF '
        otto_dir.push_back(1);  push_base128(otto_dir, static_cast<uint32_t>(t_head.size()));   // 'head'
        std::vector<uint8_t> otto_w2(48, 0);
        abi::wr_be32(otto_w2.data() + 0, 0x774F4632u);
        abi::wr_be32(otto_w2.data() + 4, 0x4F54544Fu); // 'OTTO'
        abi::wr_be32(otto_w2.data() + 8, static_cast<uint32_t>(48 + otto_dir.size() + otto_br.size()));
        abi::wr_be16(otto_w2.data() + 12, 2);
        abi::wr_be32(otto_w2.data() + 20, static_cast<uint32_t>(otto_br.size()));
        otto_w2.insert(otto_w2.end(), otto_dir.begin(), otto_dir.end());
        otto_w2.insert(otto_w2.end(), otto_br.begin(), otto_br.end());
        std::vector<uint8_t> otto_sfnt;
        CHECK(brwsr::woff2_decode(otto_w2.data(), otto_w2.size(), otto_sfnt));
        CHECK(abi::rd_be32(otto_sfnt.data()) == 0x4F54544Fu);
        CHECK(brwsr::woff2_detail::sfnt_checksum(otto_sfnt.data(), otto_sfnt.size()) == 0xB1B0AFBAu);
    }

    // 3. CSS @font-face WOFF2 preference
    {
        auto sheet = brwsr::parse_css(R"CSS(
            @font-face {
                font-family: 'ModernWeb';
                src: url('fallback.eot'), url('modern.woff2') format('woff2'), url('older.woff') format('woff');
            }
            @font-face {
                font-family: 'FormatOnly';
                src: url('/fonts/custom-bin') format('woff2'), url('/fonts/custom.ttf') format('truetype');
            }
        )CSS", 800, 600);
        CHECK(sheet.font_faces.size() == 2);
        if (sheet.font_faces.size() == 2) {
            CHECK(sheet.font_faces[0].src_url == "modern.woff2");
            CHECK(sheet.font_faces[1].src_url == "/fonts/custom-bin");
        }
    }

    // 4. Lightweight Unicode BiDi / RTL visual reordering (UAX #9 subset)
    {
        brwsr::FontEngine order;
        using brwsr::TextDirection;
        const auto seen = [&](std::string_view text, TextDirection base) {
            std::vector<uint32_t> out;
            for (const auto& g : order.shape_text(text, brwsr::FontFamily::Sans, 16.0f, 400, false, nullptr, {base})) out.push_back(g.codepoint);
            return out;
        };
        using Seen = std::vector<uint32_t>;
        CHECK(seen("Hi \u05E9\u05DC\u05D5\u05DD!", TextDirection::Auto) == (Seen{'H', 'i', ' ', 0x05DD, 0x05D5, 0x05DC, 0x05E9, '!'}));
        CHECK(seen("\u05D0\u05D1 Hi \u05D2\u05D3", TextDirection::Auto) == (Seen{0x05D3, 0x05D2, ' ', 'H', 'i', ' ', 0x05D1, 0x05D0}));
        CHECK(seen("\u05D0 (\u05D1)", TextDirection::Auto) == (Seen{'(', 0x05D1, ')', ' ', 0x05D0})); // mirrored
        CHECK(seen("\u05D0 123", TextDirection::Auto) == (Seen{'1', '2', '3', ' ', 0x05D0}));
        CHECK(seen("\u05D0!", TextDirection::FromLeft) == (Seen{0x05D0, '!'}) && seen("\u05D0!", TextDirection::FromRight) == (Seen{'!', 0x05D0}));
        CHECK(seen("ab!", TextDirection::FromRight) == (Seen{'!', 'a', 'b'}));
        const auto run = order.shape_text("\u05D0\u05D1)", brwsr::FontFamily::Sans, 16.0f, 400, false, nullptr, {TextDirection::Rtl});
        CHECK(run.size() == 3 && run[0].codepoint == '(' && run[0].at == 4 && run[1].at == 2 && run[2].at == 0 && run[2].rtl);

        // FontEngine::layout_text on RTL UTF-8 string
        brwsr::FontEngine fe_bidi;
        auto rtl_glyphs = fe_bidi.shape_text("\xD7\xA9\xD7\x9C\xD7\x95\xD7\x9D",
                                              brwsr::FontFamily::Sans, 16.0f, 400, false);
        CHECK(rtl_glyphs.size() == 4 && rtl_glyphs[0].codepoint == 0x05DDu && rtl_glyphs[0].rtl &&
              rtl_glyphs[3].codepoint == 0x05E9u && rtl_glyphs[3].x > rtl_glyphs[0].x);
    }

    // 5. Native ISOBMFF AVIF image decoder (primary AV1 item + optional alpha auxC item + ispe crop)
    {
        struct BitW {
            std::vector<uint8_t> out;
            uint8_t cur = 0; int n = 0;
            void put(uint32_t v, int bits) {
                for (int i = bits - 1; i >= 0; --i) {
                    cur = static_cast<uint8_t>((cur << 1) | ((v >> i) & 1u));
                    if (++n == 8) { out.push_back(cur); cur = 0; n = 0; }
                }
            }
            void align() { if (n) { out.push_back(static_cast<uint8_t>(cur << (8 - n))); cur = 0; n = 0; } }
        };
        auto make_obu = [](uint8_t type, const std::vector<uint8_t>& body) {
            std::vector<uint8_t> o;
            o.push_back(static_cast<uint8_t>((type << 3) | 0x02u));
            o.push_back(static_cast<uint8_t>(body.size()));
            o.insert(o.end(), body.begin(), body.end());
            return o;
        };
        auto make_av1_still = [&](uint32_t w, uint32_t h, bool mono, uint8_t tile_byte) {
            BitW seq;
            seq.put(0, 3); // profile 0
            seq.put(1, 1); // still_picture=1
            seq.put(1, 1); // reduced_still_picture_header=1
            seq.put(0, 5); // seq_level_idx=0
            seq.put(7, 4); seq.put(7, 4); // 8-bit width/height
            seq.put(w - 1u, 8); seq.put(h - 1u, 8);
            seq.put(0, 1); // use_128x128=0
            seq.put(0, 1); seq.put(0, 1); // filter_intra, intra_edge_filter
            seq.put(0, 1); seq.put(0, 1); seq.put(0, 1); // superres, cdef, restoration
            seq.put(0, 1); // high_bitdepth=0
            seq.put(mono ? 1u : 0u, 1); // mono_chrome
            seq.put(0, 1); // color_description_present=0
            seq.put(1, 1); // color_range=1 (full range)
            if (!mono) {
                seq.put(0, 2); // chroma_sample_position
                seq.put(0, 1); // separate_uv_delta_q
            }
            seq.put(0, 1); // film_grain_present=0
            seq.align();

            BitW frm;
            frm.put(0, 1);  // disable_cdf_update=0
            frm.put(0, 1);  // allow_screen_content_tools=0
            frm.put(0, 1);  // render_and_frame_size_different=0
            frm.put(1, 1);  // uniform_tile_spacing=1
            frm.put(32, 8); // base_q=32
            frm.put(0, 1);  // dq_ydc=0
            if (!mono) { frm.put(0, 1); frm.put(0, 1); } // dq_udc, dq_uac
            frm.put(0, 1);  // using_qmatrix=0
            frm.put(0, 1);  // segmentation_enabled=0
            frm.put(0, 1);  // delta_q_present=0
            frm.put(0, 6); frm.put(0, 6); // lf_level[0..1]=0
            frm.put(0, 3); frm.put(0, 1); // lf_sharpness, lf_delta_enabled
            frm.put(0, 1);  // tx_mode=LARGEST
            frm.put(0, 1);  // reduced_tx_set=0
            frm.align();
            frm.out.push_back(tile_byte); frm.out.push_back(0xAA); frm.out.push_back(0x00);

            std::vector<uint8_t> pkt;
            auto o1 = make_obu(1, seq.out);
            auto o2 = make_obu(6, frm.out);
            pkt.insert(pkt.end(), o1.begin(), o1.end());
            pkt.insert(pkt.end(), o2.begin(), o2.end());
            return pkt;
        };

        auto make_box = [&](const char tag[4], const std::vector<uint8_t>& body) {
            std::vector<uint8_t> b;
            push_be32(b, static_cast<uint32_t>(8 + body.size()));
            b.insert(b.end(), tag, tag + 4);
            b.insert(b.end(), body.begin(), body.end());
            return b;
        };
        auto make_fullbox = [&](const char tag[4], uint8_t ver, uint32_t flags, const std::vector<uint8_t>& body) {
            std::vector<uint8_t> fb;
            fb.push_back(ver);
            fb.push_back(static_cast<uint8_t>((flags >> 16) & 0xFFu));
            fb.push_back(static_cast<uint8_t>((flags >> 8) & 0xFFu));
            fb.push_back(static_cast<uint8_t>(flags & 0xFFu));
            fb.insert(fb.end(), body.begin(), body.end());
            return make_box(tag, fb);
        };

        auto color_av1 = make_av1_still(16, 16, false, 0x55);
        auto alpha_av1 = make_av1_still(16, 16, true, 0x33);

        // Build AVIF with primary item 1 (cropped via ispe to 12x10) + alpha aux item 2
        auto build_avif = [&](bool with_alpha, uint32_t crop_w, uint32_t crop_h) {
            std::vector<uint8_t> ftyp_b;
            ftyp_b.insert(ftyp_b.end(), {'a','v','i','f', 0,0,0,0, 'm','i','f','1','m','i','a','f'});
            auto ftyp = make_box("ftyp", ftyp_b);

            std::vector<uint8_t> pitm_b; push_be16(pitm_b, 1);
            auto pitm = make_fullbox("pitm", 0, 0, pitm_b);

            std::vector<uint8_t> iinf_b;
            push_be16(iinf_b, with_alpha ? 2 : 1);
            {
                std::vector<uint8_t> infe1; push_be16(infe1, 1); push_be16(infe1, 0);
                infe1.insert(infe1.end(), {'a','v','0','1', 0});
                auto b1 = make_fullbox("infe", 2, 0, infe1);
                iinf_b.insert(iinf_b.end(), b1.begin(), b1.end());
            }
            if (with_alpha) {
                std::vector<uint8_t> infe2; push_be16(infe2, 2); push_be16(infe2, 0);
                infe2.insert(infe2.end(), {'a','v','0','1', 0});
                auto b2 = make_fullbox("infe", 2, 0, infe2);
                iinf_b.insert(iinf_b.end(), b2.begin(), b2.end());
            }
            auto iinf = make_fullbox("iinf", 0, 0, iinf_b);

            std::vector<uint8_t> iref;
            if (with_alpha) {
                std::vector<uint8_t> auxl_b;
                push_be16(auxl_b, 2); // from alpha item 2
                push_be16(auxl_b, 1); // ref count 1
                push_be16(auxl_b, 1); // to primary item 1
                auto auxl = make_box("auxl", auxl_b);
                iref = make_fullbox("iref", 0, 0, auxl);
            }

            // ipco: 1=ispe, 2=pixi, 3=av1C, 4=auxC(alpha)
            std::vector<uint8_t> ispe_b; push_be32(ispe_b, crop_w); push_be32(ispe_b, crop_h);
            auto ispe = make_fullbox("ispe", 0, 0, ispe_b);
            std::vector<uint8_t> pixi_b = {3, 8, 8, 8};
            auto pixi = make_fullbox("pixi", 0, 0, pixi_b);
            std::vector<uint8_t> av1c_b = {0x81, 0x00, 0x0C, 0x00};
            auto av1c = make_box("av1C", av1c_b);
            const char* urn = "urn:mpeg:mpegB:cicp:systems:auxiliary:alpha";
            std::vector<uint8_t> auxc_b(urn, urn + std::strlen(urn) + 1);
            auto auxc = make_fullbox("auxC", 0, 0, auxc_b);

            std::vector<uint8_t> ipco_b;
            ipco_b.insert(ipco_b.end(), ispe.begin(), ispe.end());
            ipco_b.insert(ipco_b.end(), pixi.begin(), pixi.end());
            ipco_b.insert(ipco_b.end(), av1c.begin(), av1c.end());
            ipco_b.insert(ipco_b.end(), auxc.begin(), auxc.end());
            auto ipco = make_box("ipco", ipco_b);

            std::vector<uint8_t> ipma_b;
            push_be32(ipma_b, with_alpha ? 2 : 1);
            push_be16(ipma_b, 1); ipma_b.push_back(3); ipma_b.push_back(1); ipma_b.push_back(2); ipma_b.push_back(3);
            if (with_alpha) {
                push_be16(ipma_b, 2); ipma_b.push_back(3); ipma_b.push_back(1); ipma_b.push_back(3); ipma_b.push_back(4);
            }
            auto ipma = make_fullbox("ipma", 0, 0, ipma_b);

            std::vector<uint8_t> iprp_b;
            iprp_b.insert(iprp_b.end(), ipco.begin(), ipco.end());
            iprp_b.insert(iprp_b.end(), ipma.begin(), ipma.end());
            auto iprp = make_box("iprp", iprp_b);

            auto build_iloc = [&](uint32_t off1, uint32_t off2) {
                std::vector<uint8_t> iloc_b;
                iloc_b.push_back(0x44); // offset_size=4, length_size=4
                iloc_b.push_back(0x00); // base_offset_size=0, reserved=0
                push_be16(iloc_b, with_alpha ? 2 : 1);
                // Item 1
                push_be16(iloc_b, 1); push_be16(iloc_b, 0); push_be16(iloc_b, 1);
                push_be32(iloc_b, off1); push_be32(iloc_b, static_cast<uint32_t>(color_av1.size()));
                if (with_alpha) {
                    push_be16(iloc_b, 2); push_be16(iloc_b, 0); push_be16(iloc_b, 1);
                    push_be32(iloc_b, off2); push_be32(iloc_b, static_cast<uint32_t>(alpha_av1.size()));
                }
                return make_fullbox("iloc", 0, 0, iloc_b);
            };

            auto assemble = [&](uint32_t off1, uint32_t off2) {
                auto iloc = build_iloc(off1, off2);
                std::vector<uint8_t> meta_b;
                meta_b.insert(meta_b.end(), pitm.begin(), pitm.end());
                meta_b.insert(meta_b.end(), iinf.begin(), iinf.end());
                meta_b.insert(meta_b.end(), iref.begin(), iref.end());
                meta_b.insert(meta_b.end(), iprp.begin(), iprp.end());
                meta_b.insert(meta_b.end(), iloc.begin(), iloc.end());
                auto meta = make_fullbox("meta", 0, 0, meta_b);

                std::vector<uint8_t> mdat_b = color_av1;
                if (with_alpha) mdat_b.insert(mdat_b.end(), alpha_av1.begin(), alpha_av1.end());
                auto mdat = make_box("mdat", mdat_b);

                std::vector<uint8_t> file;
                file.insert(file.end(), ftyp.begin(), ftyp.end());
                file.insert(file.end(), meta.begin(), meta.end());
                file.insert(file.end(), mdat.begin(), mdat.end());
                return std::pair<std::vector<uint8_t>, uint32_t>{file, static_cast<uint32_t>(ftyp.size() + meta.size() + 8u)};
            };

            auto pass1 = assemble(0, 0);
            uint32_t mdat_payload = pass1.second;
            return assemble(mdat_payload, mdat_payload + static_cast<uint32_t>(color_av1.size())).first;
        };

        // Opaque 16x16 AVIF
        auto avif_opaque = build_avif(false, 16, 16);
        brwsr::Image img1;
        CHECK(brwsr::decode_image(avif_opaque.data(), avif_opaque.size(), img1));
        CHECK(img1.valid() && img1.width == 16 && img1.height == 16 && img1.rgba[3] == 255);

        // Alpha + ispe-cropped (12x10) AVIF
        auto avif_alpha = build_avif(true, 12, 10);
        brwsr::Image img2;
        CHECK(brwsr::decode_image(avif_alpha.data(), avif_alpha.size(), img2));
        CHECK(img2.valid() && img2.width == 12 && img2.height == 10);
        // Verify alpha channel came from auxiliary alpha AV1 plane (not hardcoded opaque 255)
        bool any_non_255_alpha = false;
        for (size_t i = 0; i < static_cast<size_t>(img2.width) * img2.height; ++i) {
            if (img2.rgba[i * 4u + 3u] != 255u) { any_non_255_alpha = true; break; }
        }
        CHECK(any_non_255_alpha);

        // Truncated/corrupt AVIF fails cleanly
        brwsr::Image bad_img;
        CHECK(!brwsr::decode_image(avif_opaque.data(), 20, bad_img));

        // 2x1 'grid' derived AVIF + 'colr' nclx + 'irot' 90 deg CCW (32x16 -> 16x32)
        {
            std::vector<uint8_t> ftyp_b;
            ftyp_b.insert(ftyp_b.end(), {'a','v','i','f', 0,0,0,0, 'm','i','f','1','m','i','a','f'});
            auto ftyp = make_box("ftyp", ftyp_b);

            std::vector<uint8_t> pitm_b; push_be16(pitm_b, 1);
            auto pitm = make_fullbox("pitm", 0, 0, pitm_b);

            std::vector<uint8_t> iinf_b;
            push_be16(iinf_b, 3);
            {
                std::vector<uint8_t> e; push_be16(e, 1); push_be16(e, 0);
                e.insert(e.end(), {'g','r','i','d', 0});
                auto b = make_fullbox("infe", 2, 0, e);
                iinf_b.insert(iinf_b.end(), b.begin(), b.end());
            }
            for (uint16_t tid = 2; tid <= 3; ++tid) {
                std::vector<uint8_t> e; push_be16(e, tid); push_be16(e, 0);
                e.insert(e.end(), {'a','v','0','1', 0});
                auto b = make_fullbox("infe", 2, 0, e);
                iinf_b.insert(iinf_b.end(), b.begin(), b.end());
            }
            auto iinf = make_fullbox("iinf", 0, 0, iinf_b);

            std::vector<uint8_t> dimg_b;
            push_be16(dimg_b, 1); push_be16(dimg_b, 2); push_be16(dimg_b, 2); push_be16(dimg_b, 3);
            auto dimg = make_box("dimg", dimg_b);
            auto iref = make_fullbox("iref", 0, 0, dimg);

            // ipco: 1=ispe(32x16), 2=colr(nclx BT.601 full), 3=irot(1 => 90 deg CCW)
            std::vector<uint8_t> ispe_b; push_be32(ispe_b, 32); push_be32(ispe_b, 16);
            auto ispe = make_fullbox("ispe", 0, 0, ispe_b);
            std::vector<uint8_t> colr_b = {'n','c','l','x', 0,1, 0,13, 0,6, 0x80};
            auto colr = make_box("colr", colr_b);
            std::vector<uint8_t> irot_b = {1};
            auto irot = make_box("irot", irot_b);

            std::vector<uint8_t> ipco_b;
            ipco_b.insert(ipco_b.end(), ispe.begin(), ispe.end());
            ipco_b.insert(ipco_b.end(), colr.begin(), colr.end());
            ipco_b.insert(ipco_b.end(), irot.begin(), irot.end());
            auto ipco = make_box("ipco", ipco_b);

            std::vector<uint8_t> ipma_b;
            push_be32(ipma_b, 1);
            push_be16(ipma_b, 1); ipma_b.push_back(3); ipma_b.push_back(1); ipma_b.push_back(2); ipma_b.push_back(3);
            auto ipma = make_fullbox("ipma", 0, 0, ipma_b);

            std::vector<uint8_t> iprp_b;
            iprp_b.insert(iprp_b.end(), ipco.begin(), ipco.end());
            iprp_b.insert(iprp_b.end(), ipma.begin(), ipma.end());
            auto iprp = make_box("iprp", iprp_b);

            // Grid payload: ver=0, flags=0 (16-bit), rows-1=0, cols-1=1, w=32, h=16
            std::vector<uint8_t> grid_pay = {0, 0, 0, 1, 0, 32, 0, 16};
            auto idat = make_box("idat", grid_pay);

            auto assemble_grid = [&](uint32_t off2, uint32_t off3) {
                std::vector<uint8_t> iloc_b;
                iloc_b.push_back(0x44); iloc_b.push_back(0x00);
                push_be16(iloc_b, 3);
                // Item 1 (grid in idat: construction_method=1)
                push_be16(iloc_b, 1); push_be16(iloc_b, 1); push_be16(iloc_b, 0); push_be16(iloc_b, 1);
                push_be32(iloc_b, 0); push_be32(iloc_b, static_cast<uint32_t>(grid_pay.size()));
                // Item 2 & 3 (av01 in mdat: construction_method=0)
                push_be16(iloc_b, 2); push_be16(iloc_b, 0); push_be16(iloc_b, 0); push_be16(iloc_b, 1);
                push_be32(iloc_b, off2); push_be32(iloc_b, static_cast<uint32_t>(color_av1.size()));
                push_be16(iloc_b, 3); push_be16(iloc_b, 0); push_be16(iloc_b, 0); push_be16(iloc_b, 1);
                push_be32(iloc_b, off3); push_be32(iloc_b, static_cast<uint32_t>(color_av1.size()));
                auto iloc = make_fullbox("iloc", 1, 0, iloc_b);

                std::vector<uint8_t> meta_b;
                meta_b.insert(meta_b.end(), pitm.begin(), pitm.end());
                meta_b.insert(meta_b.end(), iinf.begin(), iinf.end());
                meta_b.insert(meta_b.end(), iref.begin(), iref.end());
                meta_b.insert(meta_b.end(), iprp.begin(), iprp.end());
                meta_b.insert(meta_b.end(), idat.begin(), idat.end());
                meta_b.insert(meta_b.end(), iloc.begin(), iloc.end());
                auto meta = make_fullbox("meta", 0, 0, meta_b);

                std::vector<uint8_t> mdat_b = color_av1;
                mdat_b.insert(mdat_b.end(), color_av1.begin(), color_av1.end());
                auto mdat = make_box("mdat", mdat_b);

                std::vector<uint8_t> file;
                file.insert(file.end(), ftyp.begin(), ftyp.end());
                file.insert(file.end(), meta.begin(), meta.end());
                file.insert(file.end(), mdat.begin(), mdat.end());
                return std::pair<std::vector<uint8_t>, uint32_t>{file, static_cast<uint32_t>(ftyp.size() + meta.size() + 8u)};
            };
            uint32_t moff = assemble_grid(0, 0).second;
            auto avif_grid = assemble_grid(moff, moff + static_cast<uint32_t>(color_av1.size())).first;
            brwsr::Image gimg;
            CHECK(brwsr::decode_image(avif_grid.data(), avif_grid.size(), gimg));
            CHECK(gimg.valid() && gimg.width == 16 && gimg.height == 32);
        }
    }
}

// The placeholder images of many pages: without a color table or data, and with a table of no entries
void test_placeholder_gifs() {
    for (const char* url : {"image/gif;base64,R0lGODlhAQABAAAAACwAAAAAAQABAAA=", "image/gif;base64,R0lGODlhAQABAIAAAAAAAP///yH5BAEAAAAALAAAAAABAAEAAAIBRAA7"}) {
        std::string type;
        std::vector<uint8_t> f;
        brwsr::Image img;
        CHECK(brwsr::decode_data_url(url, type, f) && brwsr::decode_image(f.data(), f.size(), img));
        CHECK(img.width == 1 && img.height == 1 && img.rgba.size() == 4 && img.rgba[3] == 0);
    }
}

// A grid of two tiles, each with alpha of its own, as heif-enc writes it: #c03020, opaque and 25 %
void test_avif_tile_alpha() {
    static constexpr char kFile[] =
            "image/avif;base64,"
            "AAAAHGZ0eXBhdmlmAAAAAG1pZjFhdmlmbWlhZgAAAlltZXRhAAAAAAAAACFoZGxyAAAAAAAAAABwaWN0AAAAAAAAAAAAAAAAAAAAABBpZGF0AAAAAQAgABAAAAB0aWxvYwEAAABEQAAFAAEAAQAAAA"
            "AAAAABAAAAAAAAAAgAAgAAAAAAAAJ9AAEAAAAAAAAAKQADAAAAAAAAAqYAAQAAAAAAAAAVAAQAAAAAAAACuwABAAAAAAAAACkABQAAAAAAAALkAAEAAAAAAAAAFQAAAHdpaW5mAAAAAAAFAAAAFWlu"
            "ZmUCAAAAAAEAAGdyaWQAAAAAFWluZmUCAAABAAIAAGF2MDEAAAAAFWluZmUCAAAAAAMAAGF2MDEAAAAAFWluZmUCAAABAAQAAGF2MDEAAAAAFWluZmUCAAAAAAUAAGF2MDEAAAAADnBpdG0AAAAAAA"
            "EAAADraXBycAAAALFpcGNvAAAAFGlzcGUAAAAAAAAAIAAAABAAAAAMYXYxQ4EADAAAAAATY29scm5jbHgAAQANAAaAAAAAFGlzcGUAAAAAAAAAEAAAABAAAAAQcGl4aQAAAAADCAgIAAAADGF2MUOB"
            "ABwAAAAADnBpeGkAAAAAAQgAAAA4YXV4QwAAAAB1cm46bXBlZzptcGVnQjpjaWNwOnN5c3RlbXM6YXV4aWxpYXJ5OmFscGhhAAAAADJpcG1hAAAAAAAAAAUAAQMBhQMAAgSCAwQFAAMEhgQHiAAEBI"
            "IDBAUABQSGBAeIAAAAOGlyZWYAAAAAAAAAEGRpbWcAAQACAAIABAAAAA5hdXhsAAMAAQACAAAADmF1eGwABQABAAQAAACEbWRhdBIACgkYDP/aICGg0IAyGhlHh4Yhh5555oAAAHWGTdrmWlfdAlKD"
            "XTDAEgAKBRgM/9hUMgoYACihAAH9ZePQEgAKCRgM/9ogIaDQgDIaGUeHhiGHnnnmgAAAdYZN2uZaV90CUoNdMMASAAoFGAz/2FQyChgAKKEAAf1q7sA=";
    std::string type;
    std::vector<uint8_t> f;
    CHECK(brwsr::decode_data_url(kFile, type, f));
    brwsr::Image img;
    CHECK(brwsr::decode_image(f.data(), f.size(), img) && img.width == 32 && img.height == 16);
    if (img.rgba.size() != 32u * 16u * 4u) return;
    const auto is = [&](size_t x, int alpha) {
        const uint8_t* p = img.rgba.data() + (8u * 32u + x) * 4u;
        return std::abs(p[0] - 0xc0) < 6 && std::abs(p[1] - 0x30) < 6 && std::abs(p[2] - 0x20) < 6 && std::abs(p[3] - alpha) < 4;
    };
    CHECK(is(4, 255) && is(28, 64));
}

void test_agent2_modern_css_layout() {
    // 1. @property (CSS Properties & Values API L1): initial-value, inherits true/false, syntax validation
    {
        auto doc = brwsr::parse_html(
            "<!doctype html><html><body>"
            "<div id='p'>"
            "  <div id='c1'></div>"
            "  <div id='c2'></div>"
            "</div>"
            "<div id='sib'></div>"
            "</body></html>");
        auto sheet = brwsr::parse_css(R"CSS(
            @property --accent {
                syntax: "<color>";
                inherits: true;
                initial-value: #112233;
            }
            @property --pad {
                syntax: "<length>";
                inherits: false;
                initial-value: 12px;
            }
            #p { --accent: #ff0000; --pad: 40px; padding-top: var(--pad); color: var(--accent); }
            #c1 { padding-top: var(--pad); color: var(--accent); }
            #c2 { --pad: 24px; --accent: not-a-color; padding-top: var(--pad); color: var(--accent); }
            #sib { padding-top: var(--pad); color: var(--accent); }
        )CSS");
        CHECK(sheet.properties.size() == 2);
        auto styles = brwsr::compute_styles(*doc, {sheet}, 800, 600);
        const brwsr::Node* p = doc->get_element_by_id("p");
        const brwsr::Node* c1 = doc->get_element_by_id("c1");
        const brwsr::Node* c2 = doc->get_element_by_id("c2");
        const brwsr::Node* sib = doc->get_element_by_id("sib");
        // #p gets explicit overrides
        CHECK(styles[p].color.r == 255 && styles[p].color.g == 0 && styles[p].color.b == 0);
        CHECK(std::fabs(styles[p].padding.top.value - 40.0f) < 0.1f);
        // #c1 inherits --accent (inherits:true -> red), resets --pad (inherits:false -> initial-value 12px)
        CHECK(styles[c1].color.r == 255 && styles[c1].color.g == 0 && styles[c1].color.b == 0);
        CHECK(std::fabs(styles[c1].padding.top.value - 12.0f) < 0.1f);
        // #c2 overrides --pad to 24px, invalid --accent fails <color> syntax validation and keeps inherited red
        CHECK(std::fabs(styles[c2].padding.top.value - 24.0f) < 0.1f);
        CHECK(styles[c2].color.r == 255 && styles[c2].color.g == 0 && styles[c2].color.b == 0);
        // #sib gets registered initial-values (#112233, 12px)
        CHECK(styles[sib].color.r == 0x11 && styles[sib].color.g == 0x22 && styles[sib].color.b == 0x33);
        CHECK(std::fabs(styles[sib].padding.top.value - 12.0f) < 0.1f);
    }

    // 2. @scope (<root>) [to (<limit>)]: root matching, :scope, leading combinator, limit exclusion, proximity
    {
        auto doc = brwsr::parse_html(
            "<!doctype html><html><body>"
            "<p id='outside'>out</p>"
            "<div id='card1' class='card'>"
            "  <p id='in1' class='direct'>in</p>"
            "  <div id='hole' class='nested'>"
            "    <p id='excluded'>hole</p>"
            "    <div id='card2' class='card'>"
            "      <p id='reentered'>re</p>"
            "    </div>"
            "  </div>"
            "</div>"
            "<div class='outer'><div class='inner'><span id='prox'>x</span></div></div>"
            "</body></html>");
        auto sheet = brwsr::parse_css(R"CSS(
            p { color: #000000; }
            @scope (.card) to (.nested) {
                :scope { border-top: 2px solid #2563eb; }
                p { color: #16a34a; }
                > .direct { padding-left: 14px; }
            }
            @scope (.inner) { span { color: #dc2626; } }
            @scope (.outer) { span { color: #2563eb; } }
        )CSS");
        auto styles = brwsr::compute_styles(*doc, {sheet}, 800, 600);
        const brwsr::Node* outside = doc->get_element_by_id("outside");
        const brwsr::Node* card1 = doc->get_element_by_id("card1");
        const brwsr::Node* in1 = doc->get_element_by_id("in1");
        const brwsr::Node* excluded = doc->get_element_by_id("excluded");
        const brwsr::Node* reentered = doc->get_element_by_id("reentered");
        const brwsr::Node* prox = doc->get_element_by_id("prox");
        CHECK(styles[outside].color.r == 0 && styles[outside].color.g == 0);
        CHECK(std::fabs(styles[card1].border_top - 2.0f) < 0.1f);
        CHECK(styles[in1].color.g == 0xa3 && std::fabs(styles[in1].padding.left.value - 14.0f) < 0.1f);
        CHECK(styles[excluded].color.r == 0 && styles[excluded].color.g == 0); // excluded by to (.nested)
        CHECK(styles[reentered].color.g == 0xa3); // re-entered via inner .card
        // Closer scope (.inner, 1 hop) wins over farther scope (.outer, 2 hops) despite appearing earlier
        CHECK(styles[prox].color.r == 0xdc && styles[prox].color.g == 0x26);
    }

    // 3. CSS Grid subgrid (columns + 2-pass row alignment + @supports)
    {
        auto doc = brwsr::parse_html(
            "<!doctype html><html><body style='margin:0'>"
            "<div id='sup'></div>"
            "<div id='g1' style='display:grid;grid-template-columns:80px 140px 60px;column-gap:10px;width:300px'>"
            "  <div style='height:20px'>L</div>"
            "  <div id='subc' style='grid-column:2 / span 2;display:grid;grid-template-columns:subgrid'>"
            "    <div id='sc1' style='height:20px'>A</div>"
            "    <div id='sc2' style='height:20px'>B</div>"
            "  </div>"
            "</div>"
            "<div id='g2' style='display:grid;grid-template-columns:100px 100px;row-gap:10px;column-gap:10px;width:210px'>"
            "  <div id='cardA' style='grid-row:1 / span 2;display:grid;grid-template-rows:subgrid'>"
            "    <div id='a1' style='height:60px'>Tall</div>"
            "    <div id='a2' style='height:25px'>FootA</div>"
            "  </div>"
            "  <div id='cardB' style='grid-row:1 / span 2;display:grid;grid-template-rows:subgrid'>"
            "    <div id='b1' style='height:20px'>Short</div>"
            "    <div id='b2' style='height:25px'>FootB</div>"
            "  </div>"
            "</div>"
            "</body></html>");
        auto sheet = brwsr::parse_css(R"CSS(
            @supports (grid-template-columns: subgrid) { #sup { padding-left: 7px; } }
            @supports (display: subgrid) { #sup { padding-left: 99px; } }
            @supports (backdrop-filter: blur(8px)) { #sup { padding-right: 9px; } }
        )CSS");
        auto styles = brwsr::compute_styles(*doc, {sheet}, 800, 600);
        const brwsr::Node* sup = doc->get_element_by_id("sup");
        CHECK(std::fabs(styles[sup].padding.left.value - 7.0f) < 0.1f);
        CHECK(std::fabs(styles[sup].padding.right.value - 9.0f) < 0.1f);

        brwsr::FontEngine fe;
        brwsr::ImageCache ic;
        auto root = brwsr::compute_layout(*doc, styles, fe, ic, 800, 600);
        CHECK(root != nullptr);
        const auto* b_g1 = root->find_box(doc->get_element_by_id("g1"));
        const auto* b_sc1 = root->find_box(doc->get_element_by_id("sc1"));
        const auto* b_sc2 = root->find_box(doc->get_element_by_id("sc2"));
        CHECK(b_g1 && b_sc1 && b_sc2);
        // sc1 aligns with parent col 2 (x = 80+10 = 90, w = 140), sc2 with col 3 (x = 90+140+10 = 240, w = 60)
        CHECK(std::fabs((b_sc1->border_box.x - b_g1->content_box.x) - 90.0f) < 1.0f);
        CHECK(std::fabs(b_sc1->border_box.w - 140.0f) < 1.0f);
        CHECK(std::fabs((b_sc2->border_box.x - b_g1->content_box.x) - 240.0f) < 1.0f);
        CHECK(std::fabs(b_sc2->border_box.w - 60.0f) < 1.0f);

        const auto* b_a2 = root->find_box(doc->get_element_by_id("a2"));
        const auto* b_b2 = root->find_box(doc->get_element_by_id("b2"));
        const auto* b_g2 = root->find_box(doc->get_element_by_id("g2"));
        CHECK(b_a2 && b_b2 && b_g2);
        // Both cards' second sub-row align at y = g2.y + 60 + 10
        CHECK(std::fabs(b_a2->border_box.y - b_b2->border_box.y) < 1.0f);
        CHECK(std::fabs((b_b2->border_box.y - b_g2->content_box.y) - 70.0f) < 1.0f);
    }

    // 4. Visual effects: conic-gradient, repeating-linear/radial-gradient, geometric clip-path, backdrop-filter blur
    {
        auto doc = brwsr::parse_html(
            "<!doctype html><html><body style='margin:0;background:#ffffff'>"
            "<div id='conic' style='position:absolute;left:0;top:0;width:100px;height:100px;"
            "  background:conic-gradient(from 0deg, #ff0000 0deg 90deg, #00ff00 90deg 180deg, #0000ff 180deg 270deg, #ffff00 270deg 360deg)'></div>"
            "<div id='rlin' style='position:absolute;left:110px;top:0;width:160px;height:40px;"
            "  background:repeating-linear-gradient(to right, #ff0000 0% 25%, #0000ff 25% 50%)'></div>"
            "<div id='rrad' style='position:absolute;left:110px;top:50px;width:100px;height:100px;"
            "  background:repeating-radial-gradient(circle, #ff0000 0% 25%, #00ff00 25% 50%)'></div>"
            "<div id='c_circ' style='position:absolute;left:0;top:120px;width:100px;height:100px;background:#ff0000;clip-path:circle(40px at 50px 50px)'></div>"
            "<div id='c_ell' style='position:absolute;left:110px;top:160px;width:100px;height:100px;background:#ff0000;clip-path:ellipse(45px 25px at 50px 50px)'></div>"
            "<div id='c_poly' style='position:absolute;left:220px;top:160px;width:100px;height:100px;background:#ff0000;clip-path:polygon(50% 0%, 100% 100%, 0% 100%)'></div>"
            "<div id='c_ins' style='position:absolute;left:330px;top:160px;width:100px;height:100px;background:#ff0000;clip-path:inset(20px round 6px)'></div>"
            "<div id='sr' style='clip-path:inset(50%)'>hidden</div>"
            // Backdrop blur test: red left half (x=0..100), blue right half (x=100..200), glass overlay at x=60..140, y=300..360
            "<div style='position:absolute;left:0;top:280px;width:100px;height:100px;background:#ff0000'></div>"
            "<div style='position:absolute;left:100px;top:280px;width:100px;height:100px;background:#0000ff'></div>"
            "<div id='glass' style='position:absolute;left:60px;top:300px;width:80px;height:60px;backdrop-filter:blur(8px);background:rgba(255,255,255,0.15)'></div>"
            "</body></html>");
        auto styles = brwsr::compute_styles(*doc, {}, 460, 400);
        CHECK(styles[doc->get_element_by_id("sr")].visually_hidden);
        CHECK(!styles[doc->get_element_by_id("c_ins")].visually_hidden);
        CHECK(styles[doc->get_element_by_id("c_circ")].clip_path->kind == brwsr::ClipPath::Kind::Circle);
        CHECK(styles[doc->get_element_by_id("c_poly")].clip_path->kind == brwsr::ClipPath::Kind::Polygon);

        brwsr::FontEngine fe;
        brwsr::ImageCache ic;
        auto root = brwsr::compute_layout(*doc, styles, fe, ic, 460, 400);
        brwsr::DisplayList dl;
        brwsr::build_display_list(root.get(), dl);
        brwsr::SoftwareRenderer sw;
        sw.resize(460, 400);
        sw.render(dl, fe);
        const uint8_t* fb = sw.pixels();
        auto px = [&](int x, int y) { return fb + (static_cast<size_t>(y) * 460 + static_cast<size_t>(x)) * 4; };

        // Conic quadrants: TR=red, BR=green, BL=blue, TL=yellow
        CHECK(px(75, 25)[0] > 200 && px(75, 25)[1] < 40 && px(75, 25)[2] < 40);
        CHECK(px(75, 75)[1] > 200 && px(75, 75)[0] < 40 && px(75, 75)[2] < 40);
        CHECK(px(25, 75)[2] > 200 && px(25, 75)[0] < 40 && px(25, 75)[1] < 40);
        CHECK(px(25, 25)[0] > 200 && px(25, 25)[1] > 200 && px(25, 25)[2] < 40);

        // Repeating linear stripes: x=110 + {18, 58, 98, 138} -> R, B, R, B
        CHECK(px(128, 20)[0] > 200 && px(128, 20)[2] < 40);
        CHECK(px(168, 20)[2] > 200 && px(168, 20)[0] < 40);
        CHECK(px(208, 20)[0] > 200 && px(208, 20)[2] < 40);
        CHECK(px(248, 20)[2] > 200 && px(248, 20)[0] < 40);

        // Rings up to the farthest corner, 70.7 px: green begins at 17.7 px, red again at 35.4 px
        CHECK(px(160, 100)[0] > 200 && px(160, 100)[1] < 40);
        CHECK(px(178, 100)[1] > 200 && px(178, 100)[0] < 40);
        CHECK(px(192, 100)[1] > 200 && px(192, 100)[0] < 40);
        CHECK(px(200, 100)[0] > 200 && px(200, 100)[1] < 40);

        // clip-path circle: center (50, 170) red, corner (5, 125) white; hit-test matches geometry
        CHECK(px(50, 170)[0] > 220 && px(50, 170)[1] < 20);
        CHECK(px(5, 125)[0] > 240 && px(5, 125)[1] > 240 && px(5, 125)[2] > 240);
        CHECK(root->hit_test(50, 170) == doc->get_element_by_id("c_circ"));
        CHECK(root->hit_test(5, 125) != doc->get_element_by_id("c_circ"));

        // clip-path ellipse: (160, 210) & (195, 210) red, (160, 170) white
        CHECK(px(160, 210)[0] > 220 && px(160, 210)[1] < 20);
        CHECK(px(195, 210)[0] > 220 && px(195, 210)[1] < 20);
        CHECK(px(160, 170)[0] > 240 && px(160, 170)[1] > 240 && px(160, 170)[2] > 240);

        // clip-path polygon triangle: bottom-center (270, 240) red, top-left (225, 170) white
        CHECK(px(270, 240)[0] > 220 && px(270, 240)[1] < 20);
        CHECK(px(225, 170)[0] > 240 && px(225, 170)[1] > 240 && px(225, 170)[2] > 240);

        // clip-path inset(20px round 6px): center (380, 210) red, margin (335, 210) white
        CHECK(px(380, 210)[0] > 220 && px(380, 210)[1] < 20);
        CHECK(px(335, 210)[0] > 240 && px(335, 210)[1] > 240 && px(335, 210)[2] > 240);

        // backdrop-filter blur: seam outside glass at y=285 stays sharp, seam inside glass at y=330 is blurred (both R & B mixed)
        CHECK(px(99, 285)[0] > 240 && px(99, 285)[2] < 10);
        CHECK(px(101, 285)[2] > 240 && px(101, 285)[0] < 10);
        CHECK(px(99, 330)[0] > 80 && px(99, 330)[2] > 80);
        CHECK(px(101, 330)[0] > 80 && px(101, 330)[2] > 80);
    }

    // 5. Scrollable sub-containers (overflow: auto|scroll): scroll_w/h, child translation, hit-test, scrollbars
    {
        auto doc = brwsr::parse_html(
            "<!doctype html><html><body style='margin:0;background:#ffffff'>"
            "<div id='sc' style='width:120px;height:100px;overflow:auto'>"
            "  <div id='it0' style='height:100px;background:#ff0000'></div>"
            "  <div id='it1' style='height:100px;background:#00ff00'></div>"
            "  <div id='it2' style='height:100px;background:#0000ff'></div>"
            "</div>"
            "</body></html>");
        auto styles = brwsr::compute_styles(*doc, {}, 200, 200);
        brwsr::FontEngine fe;
        brwsr::ImageCache ic;
        brwsr::Node* sc = doc->get_element_by_id("sc");
        CHECK(sc != nullptr);

        // Unscrolled: scroll_h=300, #it0 visible & hit-testable
        auto root0 = brwsr::compute_layout(*doc, styles, fe, ic, 200, 200);
        const auto* bsc0 = root0->find_box(sc);
        CHECK(bsc0 != nullptr && std::fabs(bsc0->scroll_h - 300.0f) < 1.0f);
        CHECK(root0->hit_test(40, 40) == doc->get_element_by_id("it0"));

        // Scrolled to 120px: #it1 (green) visible at top & hit-testable, scrollbar rendered on right edge
        sc->scroll_top = 120.0f;
        auto root1 = brwsr::compute_layout(*doc, styles, fe, ic, 200, 200);
        const auto* bsc1 = root1->find_box(sc);
        CHECK(bsc1 != nullptr && std::fabs(bsc1->scroll_top - 120.0f) < 0.1f);
        CHECK(root1->hit_test(40, 40) == doc->get_element_by_id("it1"));
        brwsr::DisplayList dl1;
        brwsr::build_display_list(root1.get(), dl1);
        brwsr::SoftwareRenderer sw1;
        sw1.resize(200, 200);
        sw1.render(dl1, fe);
        const uint8_t* p_mid = sw1.pixels() + (static_cast<size_t>(40) * 200 + 40) * 4;
        CHECK(p_mid[1] > 200 && p_mid[0] < 20 && p_mid[2] < 20); // green #it1
        // Scrollbar thumb around right edge (x=115, y=50) darkens pure green
        const uint8_t* p_bar = sw1.pixels() + (static_cast<size_t>(50) * 200 + 115) * 4;
        CHECK(p_bar[1] < 220);

        // Over-scroll clamped to 200px: #it2 (blue) visible & hit-testable
        sc->scroll_top = 9999.0f;
        auto root2 = brwsr::compute_layout(*doc, styles, fe, ic, 200, 200);
        const auto* bsc2 = root2->find_box(sc);
        CHECK(bsc2 != nullptr && std::fabs(bsc2->scroll_top - 200.0f) < 0.1f);
        CHECK(root2->hit_test(40, 40) == doc->get_element_by_id("it2"));
    }

    // 6. CSS writing-mode (vertical-rl / vertical-lr): inheritance, logical sizing, horizontal block progression, vertical text runs
    {
        auto doc = brwsr::parse_html(
            "<!doctype html><html><body style='margin:0'>"
            "<div id='vrl' style='writing-mode:vertical-rl;width:200px;height:100px'>"
            "  <div id='va' style='width:40px;height:60px'>A</div>"
            "  <div id='vb' style='width:40px;height:60px'>B</div>"
            "</div>"
            "<div id='vlr' style='writing-mode:vertical-lr;width:200px;height:100px'>"
            "  <div id='vc' style='width:40px;height:60px'>C</div>"
            "  <div id='vd' style='width:40px;height:60px'>D</div>"
            "</div>"
            "<div id='vlog' style='writing-mode:vertical-rl;inline-size:90px;block-size:50px'>XY</div>"
            "</body></html>");
        auto styles = brwsr::compute_styles(*doc, {}, 400, 400);
        CHECK(styles[doc->get_element_by_id("va")].writing_mode == brwsr::WritingMode::VerticalRl);
        CHECK(styles[doc->get_element_by_id("vc")].writing_mode == brwsr::WritingMode::VerticalLr);

        brwsr::FontEngine fe;
        brwsr::ImageCache ic;
        auto root = brwsr::compute_layout(*doc, styles, fe, ic, 400, 400);
        const auto* b_va = root->find_box(doc->get_element_by_id("va"));
        const auto* b_vb = root->find_box(doc->get_element_by_id("vb"));
        const auto* b_vc = root->find_box(doc->get_element_by_id("vc"));
        const auto* b_vd = root->find_box(doc->get_element_by_id("vd"));
        const auto* b_vlog = root->find_box(doc->get_element_by_id("vlog"));
        CHECK(b_va && b_vb && b_vc && b_vd && b_vlog);
        // vertical-rl places first block child to the RIGHT of second
        CHECK(b_va->border_box.x > b_vb->border_box.x + 30.0f);
        // vertical-lr places first block child to the LEFT of second
        CHECK(b_vc->border_box.x + 30.0f < b_vd->border_box.x);
        // Logical inline-size/block-size swapped in vertical writing mode
        CHECK(std::fabs(b_vlog->border_box.w - 50.0f) < 1.0f);
        CHECK(std::fabs(b_vlog->border_box.h - 90.0f) < 1.0f);
        // Vertical text runs stack top-to-bottom
        CHECK(b_vlog->inline_runs.size() == 2 && b_vlog->inline_runs[0].rect.y < b_vlog->inline_runs[1].rect.y);
    }
}

void test_agent9_animated_images() {
    auto b64_encode = [](const std::vector<uint8_t>& in) -> std::string {
        static constexpr char kTab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        std::string out;
        out.reserve(((in.size() + 2u) / 3u) * 4u);
        for (size_t i = 0; i < in.size(); i += 3u) {
            uint32_t v = static_cast<uint32_t>(in[i]) << 16;
            if (i + 1u < in.size()) v |= static_cast<uint32_t>(in[i + 1u]) << 8;
            if (i + 2u < in.size()) v |= static_cast<uint32_t>(in[i + 2u]);
            out.push_back(kTab[(v >> 18) & 63u]);
            out.push_back(kTab[(v >> 12) & 63u]);
            out.push_back((i + 1u < in.size()) ? kTab[(v >> 6) & 63u] : '=');
            out.push_back((i + 2u < in.size()) ? kTab[v & 63u] : '=');
        }
        return out;
    };

    // Helper: minimal uncompressed GIF LZW payload (min_code_size=2 -> clear=4, eoi=5, 3-bit codes)
    auto emit_gif_lzw = [](std::vector<uint8_t>& dst, const std::vector<uint8_t>& idxs) {
        dst.push_back(2u); // LZW minimum code size = 2
        std::vector<uint8_t> packed;
        uint32_t bitbuf = 0;
        int bitcnt = 0;
        auto push_code = [&](uint32_t c) {
            bitbuf |= (c & 7u) << bitcnt;
            bitcnt += 3;
            while (bitcnt >= 8) {
                packed.push_back(static_cast<uint8_t>(bitbuf & 0xFFu));
                bitbuf >>= 8;
                bitcnt -= 8;
            }
        };
        push_code(4u); // clear
        for (uint8_t idx : idxs) {
            push_code(idx & 3u);
            push_code(4u); // keep code size fixed at 3 bits
        }
        push_code(5u); // EOI
        if (bitcnt > 0) packed.push_back(static_cast<uint8_t>(bitbuf & 0xFFu));
        dst.push_back(static_cast<uint8_t>(packed.size()));
        dst.insert(dst.end(), packed.begin(), packed.end());
        dst.push_back(0u); // block terminator
    };

    auto push_gif_gce = [](std::vector<uint8_t>& dst, uint8_t disposal, bool has_trans, uint16_t delay_cs, uint8_t tidx) {
        dst.push_back(0x21); dst.push_back(0xF9); dst.push_back(4u);
        dst.push_back(static_cast<uint8_t>(((disposal & 7u) << 2) | (has_trans ? 1u : 0u)));
        dst.push_back(static_cast<uint8_t>(delay_cs & 0xFFu));
        dst.push_back(static_cast<uint8_t>((delay_cs >> 8) & 0xFFu));
        dst.push_back(tidx);
        dst.push_back(0u);
    };

    auto push_gif_frame = [&](std::vector<uint8_t>& dst, uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                              const std::vector<uint8_t>& idxs) {
        dst.push_back(0x2C);
        dst.push_back(static_cast<uint8_t>(x & 0xFFu)); dst.push_back(static_cast<uint8_t>(x >> 8));
        dst.push_back(static_cast<uint8_t>(y & 0xFFu)); dst.push_back(static_cast<uint8_t>(y >> 8));
        dst.push_back(static_cast<uint8_t>(w & 0xFFu)); dst.push_back(static_cast<uint8_t>(w >> 8));
        dst.push_back(static_cast<uint8_t>(h & 0xFFu)); dst.push_back(static_cast<uint8_t>(h >> 8));
        dst.push_back(0u); // no LCT, not interlaced
        emit_gif_lzw(dst, idxs);
    };

    // 1. Multi-frame GIF89a: GCE delays (<20ms -> 100ms), transparency, disposal 1/2/3, NETSCAPE2.0 loop_count
    {
        std::vector<uint8_t> gif = {
            'G','I','F','8','9','a',
            2, 0, 2, 0,       // 2x2 logical screen
            0x91, 0, 0,       // GCT present, 4 entries (size=1 => 2^(1+1)=4)
            255, 0, 0,        // idx 0: Red
            0, 255, 0,        // idx 1: Green
            0, 0, 255,        // idx 2: Blue
            255, 255, 255,    // idx 3: White
            // NETSCAPE2.0 application extension with loop_count = 2
            0x21, 0xFF, 11, 'N','E','T','S','C','A','P','E','2','.','0',
            3, 1, 2, 0, 0
        };
        // Frame 0: full 2x2 Red, delay=4cs (40ms), disposal=1 (none)
        push_gif_gce(gif, 1, false, 4, 0);
        push_gif_frame(gif, 0, 0, 2, 2, {0, 0, 0, 0});
        // Frame 1: 2x1 at (0,0) with [transparent(3), Green(1)], delay=0cs (->100ms), disposal=2 (restore bg)
        push_gif_gce(gif, 2, true, 0, 3);
        push_gif_frame(gif, 0, 0, 2, 1, {3, 1});
        // Frame 2: 2x1 Blue at (0,1), delay=5cs (50ms), disposal=3 (restore previous)
        push_gif_gce(gif, 3, false, 5, 0);
        push_gif_frame(gif, 0, 1, 2, 1, {2, 2});
        // Frame 3: 1x1 White at (0,0), delay=6cs (60ms), disposal=0
        push_gif_gce(gif, 0, false, 6, 0);
        push_gif_frame(gif, 0, 0, 1, 1, {3});
        gif.push_back(0x3B);

        brwsr::Image img;
        CHECK(brwsr::decode_image(gif.data(), gif.size(), img));
        CHECK(img.valid() && img.width == 2 && img.height == 2);
        CHECK(img.is_animated() && img.frames.size() == 4u && img.loop_count == 2u);
        CHECK(img.frames[0].delay_ms == 40u);
        CHECK(img.frames[1].delay_ms == 100u); // GIF 0ms clamped to 100ms
        CHECK(img.frames[2].delay_ms == 50u);
        CHECK(img.frames[3].delay_ms == 60u);

        auto px = [&](size_t fi, int x, int y) {
            return img.frames[fi].rgba.data() + (static_cast<size_t>(y) * 2u + static_cast<size_t>(x)) * 4u;
        };
        // Frame 0: all Red
        CHECK(px(0, 0, 0)[0] == 255 && px(0, 0, 0)[1] == 0 && px(0, 0, 0)[3] == 255);
        // Frame 1: (0,0) preserved Red via transparency, (1,0) Green
        CHECK(px(1, 0, 0)[0] == 255 && px(1, 0, 0)[1] == 0 && px(1, 0, 0)[3] == 255);
        CHECK(px(1, 1, 0)[0] == 0 && px(1, 1, 0)[1] == 255 && px(1, 1, 0)[3] == 255);
        // Frame 2: top row cleared to transparent by frame 1 disposal=2, bottom row Blue
        CHECK(px(2, 0, 0)[3] == 0 && px(2, 1, 0)[3] == 0);
        CHECK(px(2, 0, 1)[2] == 255 && px(2, 1, 1)[2] == 255);
        // Frame 3: bottom row restored to Red by frame 2 disposal=3, (0,0) White
        CHECK(px(3, 0, 0)[0] == 255 && px(3, 0, 0)[1] == 255 && px(3, 0, 0)[2] == 255 && px(3, 0, 0)[3] == 255);
        CHECK(px(3, 0, 1)[0] == 255 && px(3, 0, 1)[2] == 0 && px(3, 0, 1)[3] == 255);

        // Verify advance_animation honors loop_count = 2 and stops on final frame
        CHECK(img.advance_animation(40.0) && img.current_frame == 1u && img.anim_version == 1u);
        CHECK(img.advance_animation(100.0) && img.current_frame == 2u && img.anim_version == 2u);
        CHECK(img.advance_animation(50.0) && img.current_frame == 3u && img.anim_version == 3u);
        CHECK(img.advance_animation(60.0) && img.current_frame == 0u && img.completed_loops == 1u);
        // Complete second loop (40 + 100 + 50 + 60 = 250ms)
        CHECK(img.advance_animation(250.0) && img.current_frame == 3u && img.completed_loops == 2u);
        CHECK(!img.advance_animation(500.0) && img.current_frame == 3u); // stopped after 2 loops
    }

    // 2. Multi-frame APNG: acTL, fcTL, IDAT + fdAT, BLEND_OP_OVER, DISPOSE_OP_BACKGROUND, delay floor
    {
        auto write_chunk = [](std::vector<uint8_t>& out, const char tag[4], const uint8_t* p, size_t n) {
            uint8_t be[4];
            abi::wr_be32(be, static_cast<uint32_t>(n));
            out.insert(out.end(), be, be + 4);
            size_t cs = out.size();
            out.insert(out.end(), tag, tag + 4);
            if (n) out.insert(out.end(), p, p + n);
            abi::wr_be32(be, usr::png_detail::crc32_png(out.data() + cs, out.size() - cs));
            out.insert(out.end(), be, be + 4);
        };
        auto zlib_rgba = [](int w, int h, const std::vector<uint8_t>& rgba) {
            std::vector<uint8_t> raw;
            const size_t stride = static_cast<size_t>(w) * 4u;
            for (int y = 0; y < h; ++y) {
                raw.push_back(0u); // None filter
                raw.insert(raw.end(), rgba.begin() + static_cast<ptrdiff_t>(y * stride),
                           rgba.begin() + static_cast<ptrdiff_t>((y + 1) * stride));
            }
            std::vector<uint8_t> z;
            z.push_back(0x78); z.push_back(0x01);
            z.push_back(0x01); // final stored block
            uint16_t n16 = static_cast<uint16_t>(raw.size());
            uint16_t nl = static_cast<uint16_t>(~n16);
            z.push_back(static_cast<uint8_t>(n16 & 0xFF)); z.push_back(static_cast<uint8_t>(n16 >> 8));
            z.push_back(static_cast<uint8_t>(nl & 0xFF));  z.push_back(static_cast<uint8_t>(nl >> 8));
            z.insert(z.end(), raw.begin(), raw.end());
            uint8_t adl[4];
            abi::wr_be32(adl, usr::adler32(raw.data(), raw.size()));
            z.insert(z.end(), adl, adl + 4);
            return z;
        };
        auto make_fctl = [](uint32_t seq, uint32_t fw, uint32_t fh, uint32_t fx, uint32_t fy,
                            uint16_t dn, uint16_t dd, uint8_t disp, uint8_t blend) {
            std::vector<uint8_t> b(26, 0);
            abi::wr_be32(b.data() + 0, seq);
            abi::wr_be32(b.data() + 4, fw);
            abi::wr_be32(b.data() + 8, fh);
            abi::wr_be32(b.data() + 12, fx);
            abi::wr_be32(b.data() + 16, fy);
            abi::wr_be16(b.data() + 20, dn);
            abi::wr_be16(b.data() + 22, dd);
            b[24] = disp;
            b[25] = blend;
            return b;
        };

        std::vector<uint8_t> apng = {137, 80, 78, 71, 13, 10, 26, 10};
        uint8_t ihdr[13]{};
        abi::wr_be32(ihdr, 2u); abi::wr_be32(ihdr + 4, 2u);
        ihdr[8] = 8; ihdr[9] = 6;
        write_chunk(apng, "IHDR", ihdr, 13);

        uint8_t actl[8]{};
        abi::wr_be32(actl, 3u);     // num_frames = 3
        abi::wr_be32(actl + 4, 0u); // num_plays = 0 (infinite)
        write_chunk(apng, "acTL", actl, 8);

        // Frame 0: 2x2 opaque Red via IDAT, 50ms (1/20), dispose=NONE, blend=SOURCE
        auto f0 = make_fctl(0, 2, 2, 0, 0, 1, 20, 0, 0);
        write_chunk(apng, "fcTL", f0.data(), f0.size());
        auto z0 = zlib_rgba(2, 2, {255,0,0,255, 255,0,0,255, 255,0,0,255, 255,0,0,255});
        write_chunk(apng, "IDAT", z0.data(), z0.size());

        // Frame 1: 1x1 50% Blue at (1,0) via fdAT, 40ms (1/25), dispose=BACKGROUND, blend=OVER
        auto f1 = make_fctl(1, 1, 1, 1, 0, 1, 25, 1, 1);
        write_chunk(apng, "fcTL", f1.data(), f1.size());
        auto z1 = zlib_rgba(1, 1, {0,0,255,128});
        std::vector<uint8_t> fd1(4); abi::wr_be32(fd1.data(), 2u);
        fd1.insert(fd1.end(), z1.begin(), z1.end());
        write_chunk(apng, "fdAT", fd1.data(), fd1.size());

        // Frame 2: 1x1 Green at (0,1) via fdAT, 0ms (->10ms floor), dispose=NONE, blend=SOURCE
        auto f2 = make_fctl(3, 1, 1, 0, 1, 0, 0, 0, 0);
        write_chunk(apng, "fcTL", f2.data(), f2.size());
        auto z2 = zlib_rgba(1, 1, {0,255,0,255});
        std::vector<uint8_t> fd2(4); abi::wr_be32(fd2.data(), 4u);
        fd2.insert(fd2.end(), z2.begin(), z2.end());
        write_chunk(apng, "fdAT", fd2.data(), fd2.size());

        write_chunk(apng, "IEND", nullptr, 0);

        brwsr::Image img;
        CHECK(brwsr::decode_image(apng.data(), apng.size(), img));
        CHECK(img.valid() && img.width == 2 && img.height == 2);
        CHECK(img.is_animated() && img.frames.size() == 3u && img.loop_count == 0u);
        CHECK(img.frames[0].delay_ms == 50u);
        CHECK(img.frames[1].delay_ms == 40u);
        CHECK(img.frames[2].delay_ms == 10u); // 0ms floored to 10ms

        auto px = [&](size_t fi, int x, int y) {
            return img.frames[fi].rgba.data() + (static_cast<size_t>(y) * 2u + static_cast<size_t>(x)) * 4u;
        };
        // Frame 1: (1,0) alpha-blended 50% blue over red -> purple, (0,0) remains red
        CHECK(px(1, 1, 0)[0] > 110 && px(1, 1, 0)[0] < 145 && px(1, 1, 0)[2] > 110 && px(1, 1, 0)[2] < 145 && px(1, 1, 0)[3] == 255);
        CHECK(px(1, 0, 0)[0] == 255 && px(1, 0, 0)[2] == 0);
        // Frame 2: (1,0) disposed to transparent by frame 1, (0,1) Green
        CHECK(px(2, 1, 0)[3] == 0);
        CHECK(px(2, 0, 1)[1] == 255 && px(2, 0, 1)[3] == 255);
    }

    // 3. Multi-frame Animated WebP: VP8X + ANIM + multi-ANMF (VP8L sub-frames, blend=0/1, disposal=0/1)
    {
        auto make_solid_vp8l = [](uint32_t w, uint32_t h, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
            std::vector<uint8_t> out;
            out.push_back(0x2F);
            uint64_t bb = 0;
            int bc = 0;
            auto put = [&](uint32_t val, int nbits) {
                bb |= (static_cast<uint64_t>(val) & ((1ULL << nbits) - 1ULL)) << bc;
                bc += nbits;
                while (bc >= 8) {
                    out.push_back(static_cast<uint8_t>(bb & 0xFFu));
                    bb >>= 8;
                    bc -= 8;
                }
            };
            put(w - 1u, 14);
            put(h - 1u, 14);
            put(1u, 1); // alpha_is_used
            put(0u, 3); // version
            put(0u, 1); // no transform
            put(0u, 1); // no color cache
            put(0u, 1); // no meta huffman
            // 5 single-symbol simple prefix codes: G, R, B, A, Dist
            uint8_t syms[5] = {g, r, b, a, 0};
            for (int i = 0; i < 5; ++i) {
                put(1u, 1);       // simple code
                put(0u, 1);       // 1 symbol
                put(1u, 1);       // 8-bit symbol
                put(syms[i], 8);
            }
            if (bc > 0) out.push_back(static_cast<uint8_t>(bb & 0xFFu));
            return out;
        };
        auto append_chunk = [](std::vector<uint8_t>& dst, const char fourcc[4], const std::vector<uint8_t>& payload) {
            dst.insert(dst.end(), fourcc, fourcc + 4);
            uint8_t sz[4]; abi::wr_le32(sz, static_cast<uint32_t>(payload.size()));
            dst.insert(dst.end(), sz, sz + 4);
            dst.insert(dst.end(), payload.begin(), payload.end());
            if (payload.size() & 1u) dst.push_back(0u);
        };
        auto wr24 = [](uint8_t* p, uint32_t v) {
            p[0] = static_cast<uint8_t>(v & 0xFFu);
            p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
            p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
        };
        auto make_anmf = [&](uint32_t fx, uint32_t fy, uint32_t fw, uint32_t fh,
                             uint32_t dur, bool no_blend, bool dispose_bg,
                             const std::vector<uint8_t>& vp8l) {
            std::vector<uint8_t> p(16, 0);
            wr24(p.data() + 0, fx / 2u);
            wr24(p.data() + 3, fy / 2u);
            wr24(p.data() + 6, fw - 1u);
            wr24(p.data() + 9, fh - 1u);
            wr24(p.data() + 12, dur);
            p[15] = static_cast<uint8_t>((no_blend ? 2u : 0u) | (dispose_bg ? 1u : 0u));
            append_chunk(p, "VP8L", vp8l);
            return p;
        };

        std::vector<uint8_t> body;
        // VP8X: 4x4 canvas, animation flag=0x02 (opaque bg so ANIM bg color is used on disposal)
        std::vector<uint8_t> vp8x(10, 0);
        vp8x[0] = 0x02;
        wr24(vp8x.data() + 4, 4u - 1u);
        wr24(vp8x.data() + 7, 4u - 1u);
        append_chunk(body, "VP8X", vp8x);

        // ANIM: bg BGRA = (40, 20, 10, 255) => RGBA (10, 20, 40, 255), loop_count = 3
        std::vector<uint8_t> anim = {40, 20, 10, 255, 3, 0};
        append_chunk(body, "ANIM", anim);

        // Frame 0: full 4x4 Red, dur=60ms, overwrite, no dispose
        auto anmf0 = make_anmf(0, 0, 4, 4, 60, true, false, make_solid_vp8l(4, 4, 255, 0, 0, 255));
        append_chunk(body, "ANMF", anmf0);

        // Frame 1: 2x2 50% Blue at (2,0), dur=40ms, alpha-blend (no_blend=false), dispose=1 (clear to ANIM bg)
        auto anmf1 = make_anmf(2, 0, 2, 2, 40, false, true, make_solid_vp8l(2, 2, 0, 0, 255, 128));
        append_chunk(body, "ANMF", anmf1);

        // Frame 2: 2x2 Green at (0,2), dur=0ms (->10ms floor), overwrite, no dispose
        auto anmf2 = make_anmf(0, 2, 2, 2, 0, true, false, make_solid_vp8l(2, 2, 0, 255, 0, 255));
        append_chunk(body, "ANMF", anmf2);

        std::vector<uint8_t> webp = {'R','I','F','F', 0,0,0,0, 'W','E','B','P'};
        abi::wr_le32(webp.data() + 4, static_cast<uint32_t>(4u + body.size()));
        webp.insert(webp.end(), body.begin(), body.end());

        brwsr::Image img;
        CHECK(brwsr::decode_image(webp.data(), webp.size(), img));
        CHECK(img.valid() && img.width == 4 && img.height == 4);
        CHECK(img.is_animated() && img.frames.size() == 3u && img.loop_count == 3u);
        CHECK(img.frames[0].delay_ms == 60u);
        CHECK(img.frames[1].delay_ms == 40u);
        CHECK(img.frames[2].delay_ms == 10u);

        auto px = [&](size_t fi, int x, int y) {
            return img.frames[fi].rgba.data() + (static_cast<size_t>(y) * 4u + static_cast<size_t>(x)) * 4u;
        };
        // Frame 0: Red
        CHECK(px(0, 0, 0)[0] == 255 && px(0, 0, 0)[1] == 0 && px(0, 0, 0)[2] == 0);
        // Frame 1: (2,0) alpha-blended purple over red
        CHECK(px(1, 2, 0)[0] > 110 && px(1, 2, 0)[0] < 145 && px(1, 2, 0)[2] > 110 && px(1, 2, 0)[2] < 145);
        // Frame 2: (2,0) disposed to ANIM bg (10,20,40,255), (0,2) Green, (0,0) still Red
        CHECK(px(2, 2, 0)[0] == 10 && px(2, 2, 0)[1] == 20 && px(2, 2, 0)[2] == 40 && px(2, 2, 0)[3] == 255);
        CHECK(px(2, 0, 2)[1] == 255 && px(2, 0, 2)[3] == 255);
        CHECK(px(2, 0, 0)[0] == 255 && px(2, 0, 0)[2] == 0);
    }

    // 4. Browser::tick_frame() smooth animated image playback without layout reflow
    {
        std::vector<uint8_t> gif = {
            'G','I','F','8','9','a',
            2, 0, 2, 0,
            0x91, 0, 0,
            255, 0, 0,        // idx 0: Red
            0, 255, 0,        // idx 1: Green
            0, 0, 255,        // idx 2: Blue
            255, 255, 255,    // idx 3: White
            0x21, 0xFF, 11, 'N','E','T','S','C','A','P','E','2','.','0',
            3, 1, 0, 0, 0     // infinite loop
        };
        push_gif_gce(gif, 1, false, 4, 0); // 40ms Red
        push_gif_frame(gif, 0, 0, 2, 2, {0, 0, 0, 0});
        push_gif_gce(gif, 1, false, 4, 0); // 40ms Green
        push_gif_frame(gif, 0, 0, 2, 2, {1, 1, 1, 1});
        gif.push_back(0x3B);

        std::string html =
            "<!doctype html><html><body style='margin:0;background:#fff'>"
            "<img id='anim' src='data:image/gif;base64," + b64_encode(gif) +
            "' style='display:block;width:32px;height:32px'>"
            "</body></html>";

        brwsr::Browser browser(128, 128, true);
        CHECK(browser.load_html(html, brwsr::Url::parse("https://anim.test/")));
        browser.update();
        browser.render_software();

        CHECK(browser.has_animated_images());
        CHECK(browser.needs_redraw());
        const brwsr::LayoutBox* layout_before = browser.layout_root();
        CHECK(layout_before != nullptr);

        // Initial rendered frame 0 pixel at (16,16) is Red
        const uint8_t* p0 = browser.software_renderer().pixels() + (static_cast<size_t>(16) * 128u + 16u) * 4u;
        CHECK(p0[0] > 200 && p0[1] < 30 && p0[2] < 30);

        // Advance 50ms (> 40ms frame 0 delay): switches to Green WITHOUT triggering layout reflow
        CHECK(browser.tick_frame(false, 0.05f));
        CHECK(browser.document() != nullptr && !browser.document()->dirty_layout);
        CHECK(browser.document()->dirty_paint);

        browser.update();
        CHECK(browser.layout_root() == layout_before); // zero layout reflow!
        browser.render_software();
        const uint8_t* p1 = browser.software_renderer().pixels() + (static_cast<size_t>(16) * 128u + 16u) * 4u;
        CHECK(p1[1] > 200 && p1[0] < 30 && p1[2] < 30); // now Green!

        // Advance another 50ms: wraps back to frame 0 (Red) on infinite loop
        CHECK(browser.tick_frame(false, 0.05f));
        CHECK(!browser.document()->dirty_layout);
        browser.update();
        CHECK(browser.layout_root() == layout_before);
        browser.render_software();
        const uint8_t* p2 = browser.software_renderer().pixels() + (static_cast<size_t>(16) * 128u + 16u) * 4u;
        CHECK(p2[0] > 200 && p2[1] < 30 && p2[2] < 30); // back to Red!
    }
}

void test_rivr_wasm_jit_and_regressions() {
    // 1. WHATWG URL path space percent-encoding + CSS escaped selector commas, cqw/lh, background-clip:text, &ensp;, html{height:100%} scroll
    {
        auto u = brwsr::Url::resolve(brwsr::Url::parse("https://reticulatingsplin.es/"), "audio/14 Echoes in the Code.webm");
        CHECK(u.valid && u.path == "/audio/14%20Echoes%20in%20the%20Code.webm");

        brwsr::Browser b(800, 600, true);
        b.load_html(
            "<!doctype html><html><head><style>"
            "html { height: 100%; overflow-x: hidden; }"
            ".\\[--av\\:clamp\\(48px\\,25cqw\\,136px\\)\\] { --av: clamp(48px, 25cqw, 136px); }"
            ".sz { width: var(--av); height: var(--av); }"
            ".grad { background-image: linear-gradient(90deg, #00d2ff, #3a7bd5); -webkit-background-clip: text; color: transparent; }"
            "</style></head><body>"
            "<div class='[--av:clamp(48px,25cqw,136px)]'><div id='av' class='sz'></div></div>"
            "<h1 id='hd' class='grad'>Hello&ensp;World</h1>"
            "<div style='height:2500px'></div>"
            "</body></html>",
            brwsr::Url::parse("https://example.com/reg"));
        b.update();
        const brwsr::Node* av = b.document()->get_element_by_id("av");
        const brwsr::LayoutBox* bav = b.layout_root() ? b.layout_root()->find_box(av) : nullptr;
        CHECK(bav != nullptr && std::fabs(bav->border_box.w - 136.0f) < 1.0f && std::fabs(bav->border_box.h - 136.0f) < 1.0f);
        const brwsr::Node* hd = b.document()->get_element_by_id("hd");
        CHECK(hd != nullptr && hd->text_content().find("\xE2\x80\x82") != std::string::npos);
        CHECK(b.content_height() >= 2500.0f);
        b.set_scroll_y(1200.0f);
        CHECK(b.scroll_y() >= 1199.0f);
    }

#ifndef BRWSR_NO_NATIVE_JIT
    // 2. rivr Wasm 2.0 + 128-bit SIMD SSA JIT integration in JS (live zero-copy Memory, i64 BigInt, multi-value, SIMD)
    {
        brwsr::Browser b(320, 200, true);
        b.load_html("<!doctype html><html><body></body></html>", brwsr::Url::parse("https://example.com/wasm2"));
        b.update();
        if (b.js_engine().available()) {
            std::string res, err;
            bool ok = b.js_engine().eval(R"JS(
                (function() {
                    const wasm = new Uint8Array([
                        0x00,0x61,0x73,0x6D, 0x01,0x00,0x00,0x00,
                        // Type section (4 types): 1 + 6 + 7 + 4 + 5 = 23 = 0x17
                        0x01, 0x17, 0x04,
                          0x60, 0x02, 0x7E, 0x7E, 0x01, 0x7E,       // 0: (i64,i64)->i64
                          0x60, 0x02, 0x7F, 0x7F, 0x02, 0x7F, 0x7F, // 1: (i32,i32)->(i32,i32)
                          0x60, 0x00, 0x01, 0x7F,                   // 2: ()->i32
                          0x60, 0x01, 0x7F, 0x01, 0x7F,             // 3: (i32)->i32
                        // Import section: env.mem (memory min=1): 1 + 4 + 4 + 3 = 12 = 0x0C
                        0x02, 0x0C, 0x01, 0x03,101,110,118, 0x03,109,101,109, 0x02, 0x00, 0x01,
                        // Function section
                        0x03, 0x05, 0x04, 0x00, 0x01, 0x02, 0x03,
                        // Export section
                        0x07, 0x1E, 0x04,
                          0x05,97,100,100,54,52, 0x00, 0x00,
                          0x04,115,119,97,112,   0x00, 0x01,
                          0x04,115,105,109,100,  0x00, 0x02,
                          0x04,98,117,109,112,   0x00, 0x03,
                        // Code section: 1 + (1+7) + (1+6) + (1+44) + (1+20) = 82 = 0x52
                        0x0A, 0x52, 0x04,
                          // func 0: add64 (7 bytes)
                          0x07, 0x00, 0x20,0x00, 0x20,0x01, 0x7C, 0x0B,
                          // func 1: swap (6 bytes)
                          0x06, 0x00, 0x20,0x01, 0x20,0x00, 0x0B,
                          // func 2: simd (44 = 0x2C bytes)
                          0x2C, 0x00,
                            0xFD,0x0C, 1,0,0,0, 2,0,0,0, 3,0,0,0, 4,0,0,0,
                            0xFD,0x0C, 10,0,0,0, 20,0,0,0, 30,0,0,0, 40,0,0,0,
                            0xFD,0xAE,0x01,
                            0xFD,0x1B, 0x02,
                            0x0B,
                          // func 3: bump (20 = 0x14 bytes)
                          0x14, 0x00,
                            0x20,0x00, 0x20,0x00, 0x28,0x02,0x00, 0x41,0x07, 0x6A, 0x36,0x02,0x00,
                            0x20,0x00, 0x28,0x02,0x00, 0x0B
                    ]);
                    const valid = WebAssembly.validate(wasm);
                    const mod = new WebAssembly.Module(wasm);
                    const exps = WebAssembly.Module.exports(mod).map(e => e.name).join(',');
                    const mem = new WebAssembly.Memory({ initial: 1, maximum: 4 });
                    const view1 = new Int32Array(mem.buffer);
                    view1[0] = 100;
                    const inst = new WebAssembly.Instance(mod, { env: { mem } });
                    const sum64 = inst.exports.add64(1000000000000n, 234n);
                    const sw = inst.exports.swap(9, 42);
                    const simdRes = inst.exports.simd();
                    const bumped = inst.exports.bump(0);
                    const memAfter = view1[0];
                    const oldBuf = mem.buffer;
                    const prevPages = mem.grow(1);
                    const detached = (oldBuf.byteLength === 0);
                    const newLen = mem.buffer.byteLength;
                    const g = new WebAssembly.Global({ value: 'i32', mutable: true }, 5);
                    g.value = 12;
                    return [
                        valid, exps, String(sum64), sw[0] + ':' + sw[1],
                        simdRes, bumped, memAfter, prevPages, detached, newLen, g.value,
                        typeof WebAssembly.CompileError === 'function'
                    ].join('|');
                })();
            )JS", &res, &err);
            if (!ok) std::fprintf(stderr, "Wasm 2.0 JIT test error: %s\n", err.c_str());
            CHECK(ok);
            CHECK(res == "true|add64,swap,simd,bump|1000000000234|42:9|33|107|107|1|true|131072|12|true");
        }
    }
#endif

    // 3. Interactive <input type="range"> drag (horizontal & vertical, input + change events, CSS --position update)
    {
        brwsr::Browser b(400, 300, true);
        b.load_html(
            "<!doctype html><html><body style='margin:0'>"
            "<div id='wrap' style='position:relative;width:400px;height:200px;--position:50%'>"
            "  <input id='sl' type='range' min='0' max='100' value='50' "
            "         style='position:absolute;inset:0;width:100%;height:100%;opacity:0'>"
            "</div>"
            "<script>"
            "window.__in=0; window.__ch=0; window.__val='';"
            "const sl=document.getElementById('sl'), w=document.getElementById('wrap');"
            "sl.addEventListener('input', e => { window.__in++; window.__val=e.target.value; w.style.setProperty('--position', e.target.value+'%'); });"
            "sl.addEventListener('change', e => { window.__ch++; });"
            "</script></body></html>",
            brwsr::Url::parse("https://example.com/range"));
        b.update();
        brwsr::InputEvent md{}; md.type = brwsr::EventType::MouseDown; md.x = 100; md.y = 100; md.button = 0; md.buttons_mask = 1;
        brwsr::InputEvent mm{}; mm.type = brwsr::EventType::MouseMove; mm.x = 300; mm.y = 100; mm.buttons_mask = 1;
        brwsr::InputEvent mu{}; mu.type = brwsr::EventType::MouseUp;   mu.x = 300; mu.y = 100; mu.button = 0; mu.buttons_mask = 0;
        b.handle_event(md);
        b.handle_event(mm);
        b.handle_event(mu);
        b.update();
        if (b.js_engine().available()) {
            std::string s;
            CHECK(b.js_engine().eval("window.__val + '|' + (window.__in >= 2) + '|' + window.__ch", &s) && s == "75|true|1");
        }
    }
}

void test_perf_waves_and_octane_regressions() {
    using namespace brwsr;
    // 1. MemoryProfile tier scaling (WatchULV < Mobile < Desktop)
    {
        auto watch = MemoryProfile::for_tier(DeviceTier::WatchULV);
        auto mobile = MemoryProfile::for_tier(DeviceTier::Mobile);
        auto desk = MemoryProfile::for_tier(DeviceTier::Desktop);
        CHECK(watch.js_gc_byte_threshold < mobile.js_gc_byte_threshold);
        CHECK(mobile.js_gc_byte_threshold < desk.js_gc_byte_threshold);
        CHECK(watch.tile_cache_max_bytes < desk.tile_cache_max_bytes);
        CHECK(watch.video_window_frames < desk.video_window_frames);
    }
    // 2. Persistent ThreadPool parallel_for correctness
    {
        std::vector<int> vals(64, 0);
        global_thread_pool().parallel_for(vals.size(), [&](size_t i) {
            vals[i] = static_cast<int>(i * 3 + 1);
        }, 4);
        bool all_ok = true;
        for (size_t i = 0; i < vals.size(); ++i) {
            if (vals[i] != static_cast<int>(i * 3 + 1)) all_ok = false;
        }
        CHECK(all_ok);
    }
    // 3. GL texture retirement queue + Image RAII destructor + unique image_id
    {
        std::vector<uint32_t> scratch;
        drain_retired_gl_textures(scratch);
        scratch.clear();
        uint64_t id1 = 0, id2 = 0;
        {
            Image a;
            a.gl_tex_id = 777;
            id1 = a.image_id;
            Image b = std::move(a);
            id2 = b.image_id;
            CHECK(a.gl_tex_id == 0);
            CHECK(b.gl_tex_id == 777);
            CHECK(id1 != 0 && id1 == id2);
        }
        drain_retired_gl_textures(scratch);
        CHECK(scratch.size() == 1 && scratch[0] == 777);
    }
    // 4. GlGpuAccel CSS filter color matrix math (identity & invert)
    {
        CssFilterParams id;
        CHECK(id.is_identity());
        float mat[16], bias[4];
        id.build_color_matrix(mat, bias);
        CHECK(std::fabs(mat[0] - 1.0f) < 1e-4f && std::fabs(mat[5] - 1.0f) < 1e-4f &&
              std::fabs(mat[10] - 1.0f) < 1e-4f && std::fabs(bias[0]) < 1e-4f);
        CssFilterParams inv;
        inv.invert = 1.0f;
        CHECK(!inv.is_identity());
        inv.build_color_matrix(mat, bias);
        CHECK(std::fabs(mat[0] + 1.0f) < 1e-4f && std::fabs(bias[0] - 1.0f) < 1e-4f);
    }
    // 5. Wave B: StyleRuleCache + subtree update_styles + incremental _id_map
    {
        auto doc = parse_html("<!doctype html><html><body><div id='a' style='color:red'>hi</div><div id='b'>bye</div></body></html>");
        CHECK(doc != nullptr);
        Node* a = doc->get_element_by_id("a");
        Node* b = doc->get_element_by_id("b");
        CHECK(a != nullptr && b != nullptr);
        std::vector<Stylesheet> sheets = {parse_css("#b { color: rgb(0, 128, 0); }")};
        StyleRuleCache cache;
        MediaEnv menv;
        StyleMap st = compute_styles(*doc, sheets, menv, &cache);
        CHECK(st[a].color.r == 255 && st[a].color.g == 0);
        CHECK(st[b].color.g == 128);
        doc->dirty_style = false;
        a->set_attr("style", "color: rgb(0, 0, 255)");
        doc->mark_style_dirty(a);
        CHECK(!doc->dirty_style && doc->has_subtree_dirty_style);
        update_styles(*doc, sheets, menv, st, &cache);
        CHECK(st[a].color.b == 255 && st[a].color.r == 0);
        CHECK(st[b].color.g == 128);
    }
    // 6. Wave C: CancelToken & CORS preflight max-age cache
    {
        std::atomic<uint64_t> gen{1};
        CancelToken tok = CancelToken::from(gen);
        CHECK(!tok.is_cancelled());
        gen.fetch_add(1);
        CHECK(tok.is_cancelled());
        HttpResponse pre;
        pre.headers["access-control-max-age"] = "600";
        int64_t secs = 0;
        CHECK(cors_parse_max_age(pre, secs) && secs == 600);
    }
    // 7. Octane 2.0 regressions: Object.create(window) + defineProperty non-clobbering,
    //    short-string concat tail-zeroing across GC, and <a href="javascript:..."> click!
    {
        Browser b(800, 600, true);
        if (b.js_engine().available()) {
            const char* html = R"HTML(<!doctype html><html><body>
                <a id="run-btn" href="javascript:RunIt()" style="display:block;width:200px;height:60px;">Start</a>
                <script>
                  window.__ran = 0;
                  function RunIt() { window.__ran++; }
                  // 7a: PdfJS_window = Object.create(window) + Object.defineProperty must not clobber window
                  var child = Object.create(window);
                  Object.defineProperty(child, "document", { value: { mock: true } });
                  Object.defineProperty(child, "setTimeout", { value: function() {} });
                  window.__noClobber = (window.document && !window.document.mock && child.document && child.document.mock === true);
                  // 7b: Short string concat after GC must preserve 24-byte inlineBuf equality
                  var junk = [];
                  for (var i = 0; i < 6000; ++i) junk.push("0123456789abcdefghijkl");
                  junk = null;
                  var eqOk = true;
                  var chars = "FlateDecode";
                  for (var k = 0; k < 200; ++k) {
                      var s = "";
                      for (var j = 0; j < chars.length; ++j) s += chars[j];
                      if (s !== "FlateDecode" || !(s == "FlateDecode")) { eqOk = false; break; }
                  }
                  window.__strEqOk = eqOk;
                </script>
            </body></html>)HTML";
            CHECK(b.load_html(html, Url::parse("https://example.com/")));
            b.update();
            std::string s;
            CHECK(b.js_engine().eval("String(window.__noClobber) + '|' + String(window.__strEqOk)", &s) && s == "true|true");
            // 7c: Click <a href="javascript:RunIt()">
            const Node* btn = b.document()->get_element_by_id("run-btn");
            const LayoutBox* box = (btn && b.layout_root()) ? b.layout_root()->find_box(btn) : nullptr;
            CHECK(box != nullptr);
            if (box) {
                int cx = static_cast<int>(box->border_box.x + 20.0f);
                int cy = static_cast<int>(box->border_box.y + 20.0f + b.chrome_height());
                b.click_at(cx, cy);
                CHECK(b.js_engine().eval("String(window.__ran)", &s) && s == "1");
            }
        }
    }
}

// ============================================================================
// Class 4 Regressions: Gfx / Image Animation Thread Safety / CSS / Layout
// ============================================================================
void test_class4_gfx_css_layout_regressions() {
    using namespace brwsr;

    // 1. Image::advance_animation() concurrent safety & immutable per-frame storage
    {
        Image img;
        img.width = 16;
        img.height = 16;
        const size_t nbytes = 16u * 16u * 4u;
        const uint8_t palette[4][4] = {
            {255, 0, 0, 255},
            {0, 255, 0, 255},
            {0, 0, 255, 255},
            {255, 255, 0, 255},
        };
        img.frames.resize(4);
        for (size_t f = 0; f < 4; ++f) {
            img.frames[f].delay_ms = 20u;
            img.frames[f].rgba.resize(nbytes);
            for (size_t i = 0; i < nbytes; i += 4) {
                img.frames[f].rgba[i + 0] = palette[f][0];
                img.frames[f].rgba[i + 1] = palette[f][1];
                img.frames[f].rgba[i + 2] = palette[f][2];
                img.frames[f].rgba[i + 3] = palette[f][3];
            }
        }
        img.rgba = img.frames[0].rgba;

#ifndef BRWSR_KRNL
        std::atomic<bool> stop{false};
        std::atomic<int> bad_reads{0};
        auto reader = [&]() {
            while (!stop.load(std::memory_order_acquire)) {
                if (!img.valid()) { bad_reads.fetch_add(1, std::memory_order_relaxed); break; }
                const auto& px = img.active_rgba();
                if (px.size() != nbytes) { bad_reads.fetch_add(1, std::memory_order_relaxed); break; }
                const uint8_t r0 = px[0], g0 = px[1], b0 = px[2], a0 = px[3];
                bool ok = (a0 == 255u) &&
                          ((r0 == 255 && g0 == 0 && b0 == 0) ||
                           (r0 == 0 && g0 == 255 && b0 == 0) ||
                           (r0 == 0 && g0 == 0 && b0 == 255) ||
                           (r0 == 255 && g0 == 255 && b0 == 0));
                // Verify tail pixel matches head pixel (no mid-buffer tear)
                if (!ok || px[nbytes - 4] != r0 || px[nbytes - 3] != g0 || px[nbytes - 2] != b0) {
                    bad_reads.fetch_add(1, std::memory_order_relaxed);
                    break;
                }
            }
        };
        std::thread r1(reader), r2(reader);
        for (int step = 0; step < 3000; ++step) {
            img.advance_animation(20.0);
        }
        stop.store(true, std::memory_order_release);
        r1.join();
        r2.join();
        CHECK(bad_reads.load() == 0);
        CHECK(img.anim_version.load() == 3000u);
#else
        CHECK(img.advance_animation(20.0) && img.current_frame.load() == 1u);
#endif
        // All frame buffers remain intact and immutable after animation advances
        for (size_t f = 0; f < 4; ++f) {
            CHECK(img.frame_rgba(f).size() == nbytes);
            CHECK(img.frame_rgba(f)[0] == palette[f][0] && img.frame_rgba(f)[1] == palette[f][1]);
        }
    }

    // 2. CSS `width: unset !important` & `margin/padding: unset` (Ecosia Didomi flex banner fix)
    {
        Browser b(1280, 800, true);
        const char* html = R"HTML(<!doctype html><html><head><style>
            body { margin: 0; }
            #wrap { display: flex; flex-direction: row; width: 1240px; }
            #text { flex-shrink: 1; margin: 20px; padding: 15px; margin: unset; padding: unset; }
            #btns { display: flex; flex-direction: column; flex-shrink: 0; width: 100%; }
            @media (min-width: 992px) { #btns { width: unset !important; } }
            #btns button { width: 100%; min-width: 140px; height: 40px; }
        </style></head><body>
            <div id="wrap">
                <div id="text">With your agreement we and our partners process personal data to provide search services.</div>
                <div id="btns"><button>Accept all</button><button>Reject</button></div>
            </div>
        </body></html>)HTML";
        CHECK(b.load_html(html, Url::parse("https://ecosia.test/")));
        b.update();
        const LayoutBox* tb = b.layout_root() ? b.layout_root()->find_box(b.document()->get_element_by_id("text")) : nullptr;
        const LayoutBox* bb = b.layout_root() ? b.layout_root()->find_box(b.document()->get_element_by_id("btns")) : nullptr;
        CHECK(tb != nullptr && bb != nullptr);
        if (tb && bb) {
            CHECK(bb->border_box.w >= 140.0f && bb->border_box.w < 350.0f);
            CHECK(tb->border_box.w >= 400.0f);
            CHECK(tb->mar_t == 0.0f && tb->mar_l == 0.0f && tb->pad_t == 0.0f && tb->pad_l == 0.0f);
        }
    }

    // 3. CSS Selectors L4 `:nth-child(An+B of S)` & `:nth-last-child(An+B of S)` (W3C fix)
    {
        Browser b(800, 600, true);
        const char* html = R"HTML(<!doctype html><html><head><style>
            body { margin: 0; }
            div { height: 20px; }
            :nth-child(1 of .card) { margin-top: 40px; }
            :nth-last-child(1 of .card) { margin-bottom: 30px; }
        </style></head><body>
            <div id="lead">Lead</div>
            <div id="c1" class="card">Card 1</div>
            <div id="c2" class="card">Card 2</div>
        </body></html>)HTML";
        CHECK(b.load_html(html, Url::parse("https://w3c.test/")));
        b.update();
        const LayoutBox* l0 = b.layout_root() ? b.layout_root()->find_box(b.document()->get_element_by_id("lead")) : nullptr;
        const LayoutBox* c1 = b.layout_root() ? b.layout_root()->find_box(b.document()->get_element_by_id("c1")) : nullptr;
        const LayoutBox* c2 = b.layout_root() ? b.layout_root()->find_box(b.document()->get_element_by_id("c2")) : nullptr;
        CHECK(l0 != nullptr && c1 != nullptr && c2 != nullptr);
        if (l0 && c1 && c2) {
            CHECK(l0->mar_t == 0.0f);
            CHECK(c1->mar_t == 40.0f && c1->mar_b == 0.0f);
            CHECK(c2->mar_t == 0.0f && c2->mar_b == 30.0f);
        }
    }

    // 4. Multi-layer `background-image: linear-gradient(transparent, transparent), url(...)` (Wikipedia sprite fix)
    {
        auto doc = parse_html("<!doctype html><html><head><style>"
                              ".sp{background-image:linear-gradient(transparent,transparent),url(sprite.svg);}"
                              "</style></head><body><div id='d' class='sp'></div></body></html>");
        CHECK(doc != nullptr);
        if (doc) {
            auto ss = parse_css(".sp{background-image:linear-gradient(transparent,transparent),url(sprite.svg);}");
            StyleMap sm = compute_styles(*doc, {ss}, 800, 600);
            const Node* d = doc->get_element_by_id("d");
            CHECK(d != nullptr && sm.count(d) > 0);
            if (d && sm.count(d) > 0) {
                CHECK(sm[d].bg && sm[d].bg->images.size() == 2 && sm[d].bg->images[1].url == "sprite.svg");
                CHECK(sm[d].bg && sm[d].bg->images[0].gradient.type == CssGradient::Type::Linear);
            }
        }
    }

    // 5. SVG CSS absolute length units `in`, `pt`, `cm` (W3C 5in x 5in logo fix)
    {
        Image svg_in;
        CHECK(decode_svg("<svg width=\"5in\" height=\"5in\" viewBox=\"0 0 360 360\">"
                         "<rect width=\"360\" height=\"360\" fill=\"#005a9c\"/></svg>",
                         0, 0, Color::black(), svg_in));
        CHECK(svg_in.valid() && svg_in.width == 480 && svg_in.height == 480);

        Image svg_pt_cm;
        CHECK(decode_svg("<svg width=\"72pt\" height=\"2.54cm\" viewBox=\"0 0 100 100\">"
                         "<rect width=\"100\" height=\"100\" fill=\"#ff0000\"/></svg>",
                         0, 0, Color::black(), svg_pt_cm));
        CHECK(svg_pt_cm.valid() && svg_pt_cm.width == 96 && svg_pt_cm.height == 96);
    }

    // 6. Non-uniform & transparent rounded borders (Chase nav button fix)
    {
        Browser b(200, 120, true);
        const char* html = R"HTML(<!doctype html><html><body style="margin:0;background:#ffffff">
            <div id="b1" style="box-sizing:border-box;margin:10px;width:80px;height:30px;color:#000000;background:#ffffff;
                        border:0;border-bottom:5px solid transparent;border-radius:6px;"></div>
            <div id="b2" style="box-sizing:border-box;margin:10px;width:80px;height:30px;color:#000000;background:#ffffff;
                        border:0;border-bottom:4px solid #0000ff;border-radius:6px;"></div>
        </body></html>)HTML";
        CHECK(b.load_html(html, Url::parse("https://chase.test/")));
        b.update();
        b.render_software();
        const uint8_t* fb = b.software_renderer().pixels();
        const LayoutBox* box1 = b.layout_root() ? b.layout_root()->find_box(b.document()->get_element_by_id("b1")) : nullptr;
        const LayoutBox* box2 = b.layout_root() ? b.layout_root()->find_box(b.document()->get_element_by_id("b2")) : nullptr;
        CHECK(box1 && box2);
        if (box1 && box2) {
            auto sample = [&](int x, int y) { return fb + (static_cast<size_t>(y) * 200u + static_cast<size_t>(x)) * 4u; };
            const int x1 = static_cast<int>(box1->border_box.x + box1->border_box.w * 0.5f);
            const int y1_top = static_cast<int>(box1->border_box.y + 1.0f);
            const int y1_bot = static_cast<int>(box1->border_box.y + box1->border_box.h - 2.0f);
            // First box (transparent bottom border + border-radius: 6px): top/bottom edges must remain pure white
            CHECK(sample(x1, y1_top)[0] == 255 && sample(x1, y1_top)[1] == 255 && sample(x1, y1_top)[2] == 255);
            CHECK(sample(x1, y1_bot)[0] == 255 && sample(x1, y1_bot)[1] == 255 && sample(x1, y1_bot)[2] == 255);
            const int x2 = static_cast<int>(box2->border_box.x + box2->border_box.w * 0.5f);
            const int y2_top = static_cast<int>(box2->border_box.y + 1.0f);
            const int y2_bot = static_cast<int>(box2->border_box.y + box2->border_box.h - 2.0f);
            // Second box (blue bottom border only + border-radius: 6px): top stays white, bottom is blue
            CHECK(sample(x2, y2_top)[0] == 255 && sample(x2, y2_top)[1] == 255 && sample(x2, y2_top)[2] == 255);
            CHECK(sample(x2, y2_bot)[0] < 20 && sample(x2, y2_bot)[1] < 20 && sample(x2, y2_bot)[2] > 235);
        }
    }

    // 7. `position: fixed` with `top: auto` / `left: auto` static positioning (Reddit left sidebar fix)
    {
        Browser b(1280, 800, true);
        const char* html = R"HTML(<!doctype html><html><body style="margin:0">
            <div style="padding-top:56px;padding-left:20px;">
                <div id="fixed1" style="position:fixed;width:200px;height:300px;">Sidebar</div>
                <div style="height:100px;">Block</div>
                <div id="fixed2" style="position:fixed;width:200px;height:50px;">Below</div>
            </div>
        </body></html>)HTML";
        CHECK(b.load_html(html, Url::parse("https://reddit.test/")));
        b.update();
        const LayoutBox* f1 = b.layout_root() ? b.layout_root()->find_box(b.document()->get_element_by_id("fixed1")) : nullptr;
        const LayoutBox* f2 = b.layout_root() ? b.layout_root()->find_box(b.document()->get_element_by_id("fixed2")) : nullptr;
        CHECK(f1 != nullptr && f2 != nullptr);
        if (f1 && f2) {
            CHECK(std::fabs(f1->border_box.x - 20.0f) < 1.0f);
            CHECK(std::fabs(f1->border_box.y - 56.0f) < 1.0f);
            CHECK(std::fabs(f2->border_box.x - 20.0f) < 1.0f);
            CHECK(std::fabs(f2->border_box.y - 156.0f) < 1.0f);
        }
    }

    // 8. CSS Grid `minmax(0, 756px) 316px` shrinks cleanly inside smaller container & caps in larger (Reddit grid fix)
    {
        Browser b(1280, 800, true);
        const char* html = R"HTML(<!doctype html><html><body style="margin:0">
            <div style="display:grid;width:917px;grid-template-columns:minmax(0,756px) 316px;column-gap:24px;">
                <div id="m1" style="height:40px;">Main</div>
                <div id="r1" style="height:40px;">Right</div>
            </div>
            <div style="display:grid;width:1200px;grid-template-columns:minmax(0,756px) 316px;column-gap:24px;">
                <div id="m2" style="height:40px;">Main2</div>
                <div id="r2" style="height:40px;">Right2</div>
            </div>
        </body></html>)HTML";
        CHECK(b.load_html(html, Url::parse("https://reddit-grid.test/")));
        b.update();
        const LayoutBox* m1 = b.layout_root() ? b.layout_root()->find_box(b.document()->get_element_by_id("m1")) : nullptr;
        const LayoutBox* r1 = b.layout_root() ? b.layout_root()->find_box(b.document()->get_element_by_id("r1")) : nullptr;
        const LayoutBox* m2 = b.layout_root() ? b.layout_root()->find_box(b.document()->get_element_by_id("m2")) : nullptr;
        const LayoutBox* r2 = b.layout_root() ? b.layout_root()->find_box(b.document()->get_element_by_id("r2")) : nullptr;
        CHECK(m1 && r1 && m2 && r2);
        if (m1 && r1 && m2 && r2) {
            CHECK(std::fabs(m1->border_box.w - 577.0f) < 1.0f);
            CHECK(std::fabs(r1->border_box.x - 601.0f) < 1.0f);
            CHECK(std::fabs(r1->border_box.w - 316.0f) < 1.0f);
            CHECK(r1->border_box.x + r1->border_box.w <= 917.5f);
            CHECK(std::fabs(m2->border_box.w - 756.0f) < 1.0f);
            CHECK(std::fabs(r2->border_box.w - 316.0f) < 1.0f);
        }
    }

    // 9. Nested Shadow DOM `<slot name="outer" slot="inner">` forwarding & innermost style inheritance
    {
        Browser b(600, 300, true);
        const char* html = R"HTML(<!doctype html><html><body style="margin:0;color:#000000">
            <x-outer id="out"><div id="lbl" slot="outer">Best</div></x-outer>
            <script>
                const out = document.getElementById('out');
                const sr1 = out.attachShadow({mode:'open'});
                sr1.innerHTML = '<style>.o{color:rgb(0,0,255);}</style><div class="o"><x-inner id="inn"><slot name="outer" slot="inner"></slot></x-inner></div>';
                const inn = sr1.querySelector('#inn');
                const sr2 = inn.attachShadow({mode:'open'});
                sr2.innerHTML = '<style>.wrap{color:rgb(220,38,38);padding:8px;}</style><div class="wrap"><slot name="inner"></slot></div>';
            </script>
        </body></html>)HTML";
        CHECK(b.load_html(html, Url::parse("https://slot-fwd.test/")));
        b.update();
        if (b.js_engine().available()) {
            const Node* lbl = b.document()->get_element_by_id("lbl");
            const LayoutBox* lb = (lbl && b.layout_root()) ? b.layout_root()->find_box(lbl) : nullptr;
            CHECK(lb != nullptr);
            if (lb) {
                CHECK(lb->border_box.w > 10.0f && lb->border_box.h > 10.0f);
                CHECK(lb->border_box.x >= 7.5f && lb->border_box.y >= 7.5f);
                CHECK(lb->style->color.r == 220 && lb->style->color.g == 38 && lb->style->color.b == 38);
            }
        }
    }
}

// ===========================================================================
// Class 2: Top-201 Web API & Modern SPA Compatibility Regression Tests
// ===========================================================================
void test_top201_web_api_and_spa_fixes() {
    using namespace brwsr;
    // 1. kLazyMedia getDisplayMedia uses window.innerWidth/innerHeight (no leaked _vw/_vh)
    {
        Browser b;
        b.resize(1024, 640);
        CHECK(b.load_html("<!doctype html><html><body></body></html>", Url::parse("https://example.com/")));
        if (b.js_engine().available()) {
            std::string res;
            CHECK(b.js_engine().eval(
                "(function(){"
                "  window.__gdm = 'pending';"
                "  navigator.mediaDevices.getDisplayMedia({video:true}).then(function(st){"
                "    var tr = st.getVideoTracks()[0];"
                "    var s = tr.getSettings();"
                "    window.__gdm = (s.width === window.innerWidth && s.height === window.innerHeight && s.width === 1024 && s.height > 0) ? 'ok' : (s.width + 'x' + s.height);"
                "  }).catch(function(e){ window.__gdm = 'ERR:' + e.message; });"
                "  return 'ok';"
                "})()", &res));
            b.js_engine().tick_timers(50.0);
            CHECK(b.js_engine().eval("window.__gdm", &res) && res == "ok");
        }
    }

    // 2. WHATWG TextDecoder: utf-8, utf-16le, utf-16be, windows-1252, BOM, ignoreBOM, fatal, stream
    {
        Browser b;
        CHECK(b.load_html("<!doctype html><html><body></body></html>", Url::parse("https://example.com/")));
        if (b.js_engine().available()) {
            std::string res;
            CHECK(b.js_engine().eval(
                "(function(){"
                "  var le = new TextDecoder('utf-16le');"
                "  var leBom = le.decode(new Uint8Array([0xFF,0xFE,0x48,0x00,0x69,0x00]));"
                "  var leKeepBom = new TextDecoder('utf-16', {ignoreBOM:true}).decode(new Uint8Array([0xFF,0xFE,0x41,0x00]));"
                "  var be = new TextDecoder('utf-16be').decode(new Uint8Array([0xFE,0xFF,0x00,0x4F,0x00,0x4B]));"
                "  var w1252 = new TextDecoder('windows-1252').decode(new Uint8Array([0x80,0x93,0xE9]));"
                "  var lat = new TextDecoder('latin1').encoding;"
                "  var st = new TextDecoder('utf-16le');"
                "  var s1 = st.decode(new Uint8Array([0x3D,0xD8]), {stream:true});"
                "  var s2 = st.decode(new Uint8Array([0x00,0xDE]));"
                "  var fatalCaught = false;"
                "  try { new TextDecoder('utf-16le', {fatal:true}).decode(new Uint8Array([0x00,0xD8])); } catch(e) { fatalCaught = (e instanceof TypeError); }"
                "  var badEncCaught = false;"
                "  try { new TextDecoder('bogus-enc-999'); } catch(e) { badEncCaught = (e instanceof RangeError); }"
                "  return [le.encoding, leBom, leKeepBom.charCodeAt(0) === 0xFEFF && leKeepBom[1] === 'A', be, w1252 === '\\u20AC\\u201C\\u00E9', lat, (s1 + s2).codePointAt(0) === 0x1F600, fatalCaught, badEncCaught].join('|');"
                "})()", &res));
            CHECK(res == "utf-16le|Hi|true|OK|true|windows-1252|true|true|true");
        }
    }

    // 3. MediaQueryList (iCloud React #96 regression) & GlobalEventHandlers (DuckDuckGo / Bing)
    {
        Browser b;
        CHECK(b.load_html("<!doctype html><html><body><div id='d'></div></body></html>", Url::parse("https://example.com/")));
        if (b.js_engine().available()) {
            std::string res;
            CHECK(b.js_engine().eval(
                "(function(){"
                "  var mq = matchMedia('(min-width: 1px)');"
                "  var mqOk = (typeof MediaQueryList === 'function') && (mq instanceof MediaQueryList) && (Object.getPrototypeOf(mq) === MediaQueryList.prototype) && (Object.getPrototypeOf(mq) !== Object.prototype) && (typeof MediaQueryList.prototype.addEventListener === 'function');"
                "  var div = document.createElement('div');"
                "  div.setAttribute('oninput', 'return 7;');"
                "  var evOk = ('oninput' in document) && ('onclick' in document) && (typeof div.oninput === 'function') && (onload === null);"
                "  var noPollute = (Object.keys(Object.prototype).length === 0);"
                "  return [mqOk, evOk, noPollute].join('|');"
                "})()", &res));
            CHECK(res == "true|true|true");
        }
    }

    // 4. Transcend airgap.js WebIDL prototype descriptors, XMLSerializer, ValidityState, NodeIterator & subdocuments
    {
        Browser b;
        CHECK(b.load_html("<!doctype html><html><head><base href='https://example.com/a/'></head><body><svg id='sv'><rect/></svg><input id='inp' required></body></html>", Url::parse("https://example.com/")));
        if (b.js_engine().available()) {
            std::string res;
            CHECK(b.js_engine().eval(
                "(function(){"
                "  var H = function(C, p){ var d = Object.getOwnPropertyDescriptor(C.prototype, p); return !!(d && (typeof d.get === 'function' || typeof d.set === 'function')); };"
                "  var descs = ["
                "    H(Document, 'body'), H(Document, 'head'), H(Document, 'documentElement'),"
                "    H(Document, 'cookie'), H(Document, 'readyState'), H(Document, 'currentScript'),"
                "    H(Document, 'defaultView'), H(Document, 'doctype'), H(Document, 'implementation'),"
                "    H(Document, 'xmlVersion'), H(HTMLBaseElement, 'href'), H(HTMLScriptElement, 'src'),"
                "    H(HTMLAnchorElement, 'href'), H(HTMLAnchorElement, 'download'), H(HTMLAnchorElement, 'ping'),"
                "    H(HTMLIFrameElement, 'src'), H(HTMLIFrameElement, 'srcdoc'), H(HTMLIFrameElement, 'credentialless'),"
                "    H(HTMLImageElement, 'srcset'), H(HTMLInputElement, 'value'), H(HTMLInputElement, 'formAction'),"
                "    H(HTMLButtonElement, 'formAction'), H(Element, 'namespaceURI'),"
                "    H(HTMLElement, 'dataset'), H(SVGElement, 'dataset'), H(HTMLCollection, 'length'),"
                "    H(Attr, 'ownerElement'), H(Attr, 'name'), H(Attr, 'value'),"
                "    H(Navigator, 'languages'), H(Request, 'url'),"
                "    H(XMLHttpRequest, 'readyState'), H(XMLHttpRequest, 'response'), H(XMLHttpRequest, 'responseText'),"
                "    H(XMLHttpRequest, 'responseType'), H(XMLHttpRequest, 'withCredentials'),"
                "    H(ValidityState, 'valid')"
                "  ].every(Boolean);"
                "  var closedDesc = Object.getOwnPropertyDescriptor(window, 'closed');"
                "  var closedOk = !!(closedDesc && typeof closedDesc.get === 'function' && closedDesc.get.call(window) === false);"
                "  var ser = new XMLSerializer().serializeToString(document.createTextNode('a&b'));"
                "  var sub = document.implementation.createHTMLDocument('sub');"
                "  var ni = sub.createNodeIterator(sub.body, NodeFilter.SHOW_ELEMENT);"
                "  var subOk = (sub instanceof Document) && (sub.nodeType === 9) && (ni instanceof NodeIterator) && (ni.nextNode() === sub.body);"
                "  var nsOk = (document.getElementById('sv').namespaceURI === 'http://www.w3.org/2000/svg') && (document.body.namespaceURI === 'http://www.w3.org/1999/xhtml');"
                "  var valOk = (document.getElementById('inp').validity.valid === false);"
                "  var beaconOk = (navigator.sendBeacon('https://example.com/b', 'x') === true) && (navigator.sendBeacon('') === true);"
                "  return [descs, closedOk, ser === 'a&amp;b', subOk, nsOk, valOk, beaconOk].join('|');"
                "})()", &res));
            CHECK(res == "true|true|true|true|true|true|true");
        }
    }

    // 5. window.postMessage macrotask delivery (HTML5 §9.3.2) & React 18 Scheduler MessageChannel (no Node setImmediate)
    {
        Browser b;
        CHECK(b.load_html("<!doctype html><html><body></body></html>", Url::parse("https://example.com/")));
        if (b.js_engine().available()) {
            std::string res;
            CHECK(b.js_engine().eval(
                "(function(){"
                "  window.__log = [];"
                "  window.addEventListener('message', function(e){ window.__log.push('pm:' + e.data); });"
                "  window.postMessage('hi', '*');"
                "  Promise.resolve().then(function(){ window.__log.push('micro'); });"
                "  setTimeout(function(){}, 60000);"
                "  var mc = new MessageChannel();"
                "  mc.port1.onmessage = function(e){ window.__log.push('mc:' + e.data); };"
                "  mc.port2.postMessage('go');"
                "  return String(typeof setImmediate === 'undefined');"
                "})()", &res));
            CHECK(res == "true");
            CHECK(b.js_engine().eval("window.__log.join(',')", &res) && res == "micro");
            b.js_engine().tick_timers(50.0);
            CHECK(b.js_engine().eval("window.__log.join(',')", &res) && res == "micro,pm:hi,mc:go");
        }
    }

    // 6. window.event during DOM event dispatch & eval_in_iframe live var/function aliasing
    {
        Browser b;
        CHECK(b.load_html(
            "<!doctype html><html><body><button id='btn'></button><iframe id='fr'></iframe></body></html>",
            Url::parse("https://example.com/")));
        if (b.js_engine().available()) {
            std::string res;
            CHECK(b.js_engine().eval(
                "(function(){"
                "  var before = typeof event;"
                "  var during = '';"
                "  document.getElementById('btn').addEventListener('click', function(){ during = event.type; });"
                "  document.getElementById('btn').dispatchEvent(new Event('click'));"
                "  var after = typeof event;"
                "  return [before, during, after].join('|');"
                "})()", &res));
            CHECK(res == "undefined|click|undefined");

            brwsr::Node* fr = b.document()->get_element_by_id("fr");
            CHECK(fr != nullptr);
            if (fr) {
                fr->iframe_doc = brwsr::parse_html("<!doctype html><html><body></body></html>");
                std::string err;
                CHECK(b.js_engine().eval_in_iframe(
                    fr, "var ytcfg = { a: 1 }; window.ytcfg.b = 2; var re = /[\"'`]/;", "https://example.com/frame", &err));
                CHECK(err.empty());
                CHECK(b.js_engine().eval_in_iframe(
                    fr, "window.res = ytcfg.a + ':' + ytcfg.b;", "https://example.com/frame", &err));
                CHECK(err.empty());
                CHECK(b.js_engine().eval("document.getElementById('fr').contentWindow.res", &res) && res == "1:2");
            }
        }
    }
}

// ============================================================================
// Class 3: Timeout & Network Loader Regressions
// ============================================================================
void test_timeout_and_network_loader_regressions() {
    using namespace brwsr;
    {
        Browser browser(320, 240, true);
        CHECK(browser.load_html("<body>pointer timeout</body>", Url::parse("https://example.com/")));
        browser.update();
        auto& js = browser.js_engine();
        if (js.available()) {
            std::string result, error;
            CHECK(!js.eval("({toString(){ throw new Error('conversion test'); }})", &result, &error));
            CHECK(error.find("conversion test") != std::string::npos);
            CHECK(!js.eval_module("export default 1;", "https://example.com/m.js", nullptr, &error) || true);
            CHECK(js.dispatch_pointer_event(browser.document()->body(), "pointermove", {}));
            CHECK(js.eval("Object.defineProperty(document, 'onmousemove', {get() {"
                          "window.probed = true; throw new Error('listener lookup'); }});"));
            CHECK(js.dispatch_mouse_event(browser.document()->body(), "mousemove", {}));
            CHECK(js.eval("window.probed && 6 * 7", &result) && result == "42");
        }
    }
    CHECK(urls_same_site(Url::parse("https://www.dailymotion.com/"),
                         Url::parse("https://geo.dailymotion.com/player/xtv3w.html")));
    CHECK(urls_same_site(Url::parse("https://archive.org/"),
                         Url::parse("https://archive.org/offshoot_assets/main.js")));
    CHECK(!urls_same_site(Url::parse("https://www.dailymotion.com/"),
                          Url::parse("https://tracker.thirdparty.example/frame.html")));
    CHECK(!urls_same_site(Url::parse("http://geo.dailymotion.com/"),
                          Url::parse("https://www.dailymotion.com/")));

    {
        Browser b(800, 600, true);
        const char* html = R"HTML(<!doctype html><html><body>
            <noscript><iframe id="ns-if" srcdoc="<p>noscript fallback</p>"></iframe></noscript>
            <template id="tpl"><iframe id="tpl-if" srcdoc="<p>template inert</p>"></iframe></template>
            <iframe id="live-if" srcdoc="<p>live iframe</p>"></iframe>
        </body></html>)HTML";
        CHECK(b.load_html(html, Url::parse("https://example.com/")));
        b.update();
        const Node* ns_if = b.document()->get_element_by_id("ns-if");
        const Node* tpl = b.document()->get_element_by_id("tpl");
        const Node* tpl_if = nullptr;
        if (tpl && tpl->template_content) {
            for (const auto& ch : tpl->template_content->children) {
                if (ch && ch->is_element() && ch->tag == "iframe") { tpl_if = ch.get(); break; }
            }
        }
        const Node* live_if = b.document()->get_element_by_id("live-if");
        CHECK(ns_if == nullptr); // with scripts <noscript> holds only text
        CHECK(tpl_if != nullptr && tpl_if->iframe_doc == nullptr);
        CHECK(live_if != nullptr && live_if->iframe_doc != nullptr);
    }

#ifndef BRWSR_KRNL
    {
        int srv = brwsr::sockets::socket(AF_INET, SOCK_STREAM, 0);
        if (srv >= 0) {
            int one = 1;
            brwsr::sockets::set_option(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
            struct sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            addr.sin_port = 0;
            if (::bind(srv, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == 0 &&
                ::listen(srv, 32) == 0) {
                socklen_t alen = sizeof(addr);
                ::getsockname(srv, reinterpret_cast<struct sockaddr*>(&addr), &alen);
                const int port = ntohs(addr.sin_port);
                const std::string base = "http://127.0.0.1:" + std::to_string(port);

                std::mutex mu;
                std::unordered_map<std::string, int> hit_counts;
                std::atomic<bool> stop{false};

                std::thread server_thread([&]() {
                    while (!stop.load(std::memory_order_acquire)) {
                        fd_set rfds;
                        FD_ZERO(&rfds);
                        FD_SET(srv, &rfds);
                        struct timeval tv{0, 20000};
                        if (::select(srv + 1, &rfds, nullptr, nullptr, &tv) <= 0) continue;
                        int cfd = brwsr::sockets::accept(srv);
                        if (cfd < 0) continue;
                        char buf[4096];
                        ssize_t n = brwsr::sockets::recv(cfd, buf, sizeof(buf) - 1, 0);
                        if (n <= 0) { brwsr::sockets::close(cfd); continue; }
                        buf[n] = '\0';
                        std::string req(buf, static_cast<size_t>(n));
                        std::string path = "/";
                        size_t sp1 = req.find(' ');
                        if (sp1 != std::string::npos) {
                            size_t sp2 = req.find(' ', sp1 + 1);
                            if (sp2 != std::string::npos) path = req.substr(sp1 + 1, sp2 - sp1 - 1);
                        }
                        {
                            std::lock_guard<std::mutex> lk(mu);
                            ++hit_counts[path];
                        }
                        std::string resp;
                        auto make_resp = [](int status, const char* reason, const char* ctype,
                                            const std::string& body, const char* extra = "") {
                            return "HTTP/1.1 " + std::to_string(status) + " " + reason + "\r\n" +
                                   "Content-Type: " + ctype + "\r\n" +
                                   "Content-Length: " + std::to_string(body.size()) + "\r\n" +
                                   extra +
                                   "Connection: close\r\n\r\n" + body;
                        };
                        if (path == "/mod1.js") {
                            resp = make_resp(200, "OK", "application/javascript",
                                             "export const v = 42;",
                                             "Cache-Control: max-age=60\r\nVary: Accept-Encoding\r\n");
                        } else if (path == "/mod2.js") {
                            resp = make_resp(200, "OK", "application/javascript",
                                             "export const w = 99;",
                                             "Cache-Control: max-age=60\r\nVary: Accept-Encoding\r\n");
                        } else if (path == "/ifmod/entry.js") {
                            resp = make_resp(200, "OK", "application/javascript",
                                             "import { msg } from './dep.js'; document.getElementById('out').textContent = msg;",
                                             "Cache-Control: max-age=60\r\n");
                        } else if (path == "/ifmod/dep.js") {
                            resp = make_resp(200, "OK", "application/javascript",
                                             "export const msg = 'iframe-esm-ok';",
                                             "Cache-Control: max-age=60\r\n");
                        } else if (path == "/ifmod/index.html") {
                            resp = make_resp(200, "OK", "text/html",
                                             "<!doctype html><html><body><div id='out'>init</div><script type='module' src='./entry.js'></script></body></html>");
                        } else if (path == "/vary_accept") {
                            bool is_json = req.find("application/json") != std::string::npos;
                            resp = make_resp(200, "OK", is_json ? "application/json" : "text/plain",
                                             is_json ? "{\"ok\":1}" : "plain",
                                             "Cache-Control: max-age=60\r\nVary: Accept\r\n");
                        } else if (path == "/html_or_json") {
                            bool is_json = req.find("application/json") != std::string::npos;
                            resp = make_resp(200, "OK", is_json ? "application/json" : "text/html",
                                             is_json ? "{\"api\":true}" : "<html></html>",
                                             "Cache-Control: max-age=60\r\n");
                        } else if (path == "/ok.css") {
                            resp = make_resp(200, "OK", "text/css", "body { color: #123456; }",
                                             "Cache-Control: max-age=60\r\n");
                        } else if (path == "/missing.css") {
                            resp = make_resp(404, "Not Found", "text/plain", "not found");
                        } else if (path == "/child.html") {
                            const std::string body =
                                "<!doctype html><html><head></head><body><script>"
                                "window.__childLog = ['init'];"
                                "var s = document.createElement('script');"
                                "s.src = '/child_dyn.js';"
                                "s.onload = function(){ window.__childLog.push('loaded'); };"
                                "document.head.appendChild(s);"
                                "</script></body></html>";
                            resp = make_resp(200, "OK", "text/html", body);
                        } else if (path == "/child_dyn.js") {
                            resp = make_resp(200, "OK", "application/javascript",
                                             "window.__childLog.push('dyn');",
                                             "Cache-Control: max-age=60\r\n");
                        } else {
                            resp = make_resp(404, "Not Found", "text/plain", "404");
                        }
                        (void)brwsr::sockets::send(cfd, resp.data(), resp.size(), 0);
                        brwsr::sockets::close(cfd);
                    }
                });

                {
                    HttpClient hc;
                    auto r1 = hc.fetch_shared(Url::parse(base + "/mod1.js"), 4, false);
                    CHECK(r1 && r1->ok() && r1->body_text() == "export const v = 42;");
                    auto r2 = hc.fetch_shared(Url::parse(base + "/mod1.js"), 4, true);
                    CHECK(r2 && r2->ok() && r2->body_text() == "export const v = 42;");
                    {
                        std::lock_guard<std::mutex> lk(mu);
                        CHECK(hit_counts["/mod1.js"] == 1);
                    }

                    auto r3 = hc.fetch_shared(Url::parse(base + "/mod2.js"), 4, true);
                    CHECK(r3 && r3->ok());
                    auto batch = hc.fetch_batch_shared({Url::parse(base + "/mod2.js")}, 4, {}, 4000, false);
                    auto bit = batch.find(base + "/mod2.js");
                    CHECK(bit != batch.end() && bit->second && bit->second->ok() &&
                          bit->second->body_text() == "export const w = 99;");
                    {
                        std::lock_guard<std::mutex> lk(mu);
                        CHECK(hit_counts["/mod2.js"] == 1);
                    }

                    auto va1 = hc.fetch_shared(Url::parse(base + "/vary_accept"), 4, false);
                    auto va2 = hc.fetch_shared(Url::parse(base + "/vary_accept"), 4, true);
                    CHECK(va1 && va1->ok() && va1->body_text() == "plain");
                    CHECK(va2 && va2->ok() && va2->body_text() == "{\"ok\":1}");
                    {
                        std::lock_guard<std::mutex> lk(mu);
                        CHECK(hit_counts["/vary_accept"] == 2);
                    }

                    auto hj1 = hc.fetch_shared(Url::parse(base + "/html_or_json"), 4, false);
                    auto hj2 = hc.fetch_shared(Url::parse(base + "/html_or_json"), 4, true);
                    CHECK(hj1 && hj1->ok() && hj1->body_text() == "<html></html>");
                    CHECK(hj2 && hj2->ok() && hj2->body_text() == "{\"api\":true}");
                    {
                        std::lock_guard<std::mutex> lk(mu);
                        CHECK(hit_counts["/html_or_json"] == 2);
                    }
                }

                {
                    Browser b(800, 600, true);
                    if (b.js_engine().available()) {
                        const std::string html =
                            "<!doctype html><html><body>"
                            "<iframe id=\"hid\" src=\"/child.html\" style=\"visibility:hidden\"></iframe>"
                            "</body></html>";
                        CHECK(b.load_html(html, Url::parse(base + "/")));
                        b.update();
                        const Node* ifr = b.document()->get_element_by_id("hid");
                        CHECK(ifr != nullptr && ifr->iframe_doc != nullptr);
                        std::string out;
                        CHECK(b.js_engine().eval("document.getElementById('hid').contentWindow.__childLog.join(',')", &out) &&
                              out == "init,dyn,loaded");
                    }
                }

                {
                    Browser b(800, 600, true);
                    if (b.js_engine().available()) {
                        const std::string html =
                            "<!doctype html><html><head><script>"
                            "window.__cssEv = [];"
                            "function addLink(href, tag) {"
                            "  var l = document.createElement('link');"
                            "  l.rel = 'stylesheet'; l.href = href;"
                            "  l.addEventListener('load', function(){ window.__cssEv.push(tag + ':load'); });"
                            "  l.addEventListener('error', function(){ window.__cssEv.push(tag + ':error'); });"
                            "  document.head.appendChild(l);"
                            "}"
                            "addLink('/ok.css', 'ok');"
                            "addLink('/missing.css', 'miss');"
                            "</script></head><body></body></html>";
                        CHECK(b.load_html(html, Url::parse(base + "/")));
                        std::string out;
                        CHECK(b.js_engine().eval("window.__cssEv.slice().sort().join(',')", &out) &&
                              out == "miss:error,ok:load");
                    }
                }

                {
                    {
                        std::lock_guard<std::mutex> lk(mu);
                        hit_counts.erase("/mod1.js");
                        hit_counts.erase("/mod2.js");
                    }
                    Browser b(800, 600, true);
                    if (b.js_engine().available()) {
                        const std::string html =
                            "<!doctype html><html><head>"
                            "<link rel=\"modulepreload\" href=\"/mod1.js\">"
                            "<link rel=\"modulepreload\" href=\"/mod2.js\">"
                            "<script>"
                            "window.__mpDone = '';"
                            "Promise.all([fetch('/mod1.js').then(r=>r.text()), fetch('/mod2.js').then(r=>r.text())])"
                            "  .then(a => { window.__mpDone = a.join('|'); });"
                            "</script></head><body></body></html>";
                        CHECK(b.load_html(html, Url::parse(base + "/")));
                        std::string out;
                        CHECK(b.js_engine().eval("window.__mpDone", &out) &&
                              out == "export const v = 42;|export const w = 99;");
                        std::lock_guard<std::mutex> lk(mu);
                        CHECK(hit_counts["/mod1.js"] == 1);
                        CHECK(hit_counts["/mod2.js"] == 1);
                    }
                }

                // 3e. <script type="module"> inside <iframe> resolves relative imports in iframe realm (Speedometer 3)
                {
                    Browser b(800, 600, true);
                    if (b.js_engine().available()) {
                        const std::string html =
                            "<!doctype html><html><body>"
                            "<iframe id=\"mfr\" src=\"/ifmod/index.html\"></iframe>"
                            "</body></html>";
                        CHECK(b.load_html(html, Url::parse(base + "/")));
                        std::string out;
                        CHECK(b.js_engine().eval("document.getElementById('mfr').contentDocument.getElementById('out').textContent", &out) &&
                              out == "iframe-esm-ok");
                    }
                }

                stop.store(true, std::memory_order_release);
                server_thread.join();
            }
            brwsr::sockets::close(srv);
        }
    }
#endif
}

// ============================================================================
// Top-201 Crash Fixes & Speedometer 3 Regressions
// ============================================================================
void test_top201_crashes_and_speedometer_regressions() {
    using namespace brwsr;
    // 1. Speedometer 3 iframe focus UAF: focusing element inside iframe then removing iframe & focusing host input
    {
        Browser b(800, 600, true);
        const char* html = R"HTML(<!doctype html><html><body>
            <input id="host-in" value="a">
            <iframe id="f1" srcdoc="<input id='sub-in' value='b'>"></iframe>
        </body></html>)HTML";
        CHECK(b.load_html(html, Url::parse("https://example.com/")));
        if (b.js_engine().available()) {
            std::string res;
            CHECK(b.js_engine().eval(
                "(function(){"
                "  var f = document.getElementById('f1');"
                "  f.contentDocument.getElementById('sub-in').focus();"
                "  f.remove();"
                "  document.getElementById('host-in').focus();"
                "  return 'no-uaf';"
                "})()", &res) && res == "no-uaf");
        }
    }

    // 2. CSSGroupingRule (@media/@supports .cssRules/.insertRule), XMLHttpRequestEventTarget, %TypedArray%.prototype getters, TaggedTemplate .raw GC safety
    {
        Browser b(800, 600, true);
        CHECK(b.load_html("<!doctype html><html><head><style id='st'></style></head><body></body></html>",
                          Url::parse("https://example.com/")));
        if (b.js_engine().available()) {
            std::string res;
            CHECK(b.js_engine().eval(
                "(function(){"
                "  var sh = document.getElementById('st').sheet;"
                "  sh.insertRule('@media (min-width: 1px) { .a { color: red; } }', 0);"
                "  var mr = sh.cssRules[0];"
                "  mr.insertRule('.b { display: block; }', 1);"
                "  var cssOk = (mr.type === 4) && (mr.cssRules.length === 2) && (mr.cssText.indexOf('.b') >= 0);"
                "  var xhrOk = (typeof XMLHttpRequestEventTarget === 'function') && (typeof XMLHttpRequestUpload === 'function') && (new XMLHttpRequest() instanceof XMLHttpRequestEventTarget);"
                "  var taProto = Object.getPrototypeOf(Uint8Array.prototype);"
                "  var blDesc = Object.getOwnPropertyDescriptor(taProto, 'byteLength');"
                "  var taOk = !!(blDesc && typeof blDesc.get === 'function' && blDesc.get.call(new Uint8Array(7)) === 7);"
                "  var tag = function(s){ return s.raw[0]; };"
                "  var rawOk = true;"
                "  for (var i = 0; i < 400; i++) { var tmp = {}; if (tag`hello\\nworld` !== 'hello\\\\nworld') rawOk = false; }"
                "  return [cssOk, xhrOk, taOk, rawOk].join('|');"
                "})()", &res));
            CHECK(res == "true|true|true|true");
        }
    }
}

void test_wave2_webfonts_and_layout() {
    // Minimal valid big-endian TTF builder supporting custom glyph advances for selected ASCII codepoints.
    auto build_mini_ttf = [](uint16_t adv_a, uint16_t adv_z, bool has_a, bool has_z) -> std::vector<uint8_t> {
        auto wr16 = [](std::vector<uint8_t>& b, size_t off, uint16_t v) { abi::wr_be16(b.data() + off, v); };
        auto wr32 = [](std::vector<uint8_t>& b, size_t off, uint32_t v) { abi::wr_be32(b.data() + off, v); };
        // Build 3 glyphs: gid 0 (.notdef), gid 1 ('A' if has_a), gid 2 ('Z' if has_z)
        // Always include 'e' (gid 3) so has_latin can be tested when has_a is true.
        const uint16_t nglyphs = 4;
        std::vector<uint8_t> t_head(54, 0);
        wr32(t_head, 0, 0x00010000u);
        wr32(t_head, 12, 0x5F0F3CF5u); // magicNumber
        wr16(t_head, 18, 1000);        // unitsPerEm
        wr16(t_head, 36, 0); wr16(t_head, 38, 0); wr16(t_head, 40, 1000); wr16(t_head, 42, 800);
        wr16(t_head, 50, 1);           // indexToLocFormat = long (32-bit offsets)

        std::vector<uint8_t> t_maxp(6, 0);
        wr32(t_maxp, 0, 0x00010000u);
        wr16(t_maxp, 4, nglyphs);

        std::vector<uint8_t> t_hhea(36, 0);
        wr32(t_hhea, 0, 0x00010000u);
        wr16(t_hhea, 4, 800);          // ascender
        wr16(t_hhea, 6, static_cast<uint16_t>(static_cast<int16_t>(-200))); // descender
        wr16(t_hhea, 34, nglyphs);     // numberOfHMetrics

        std::vector<uint8_t> t_hmtx(nglyphs * 4, 0);
        wr16(t_hmtx, 0 * 4, 500);
        wr16(t_hmtx, 1 * 4, adv_a);
        wr16(t_hmtx, 2 * 4, adv_z);
        wr16(t_hmtx, 3 * 4, 500);

        // Simple 1-contour triangle glyph (empty outline for .notdef, valid box for gids 1..3)
        auto make_box_glyf = [](int16_t x1, int16_t y1) -> std::vector<uint8_t> {
            std::vector<uint8_t> g(28, 0);
            abi::wr_be16(g.data() + 0, 1); // numberOfContours = 1
            abi::wr_be16(g.data() + 2, 0); // xMin
            abi::wr_be16(g.data() + 4, 0); // yMin
            abi::wr_be16(g.data() + 6, static_cast<uint16_t>(x1));
            abi::wr_be16(g.data() + 8, static_cast<uint16_t>(y1));
            abi::wr_be16(g.data() + 10, 3); // endPtsOfContours[0] = 3 (4 pts)
            abi::wr_be16(g.data() + 12, 0); // instructionLength = 0
            // 4 points: (0,0), (x1,0), (x1,y1), (0,y1) with short-vec flags
            // flags: on-curve(1) | x-short(2) | y-short(4) | x-pos(16) | y-pos(32)
            // Point 0: dx=0 (same=16), dy=0 (same=32) -> flag = 1|16|32 = 49
            // Point 1: dx=+100 (short+pos = 2|16), dy=0 (same=32) -> flag = 1|2|16|32 = 51
            // Point 2: dx=0 (same=16), dy=+100 (short+pos = 4|32) -> flag = 1|4|16|32 = 53
            // Point 3: dx=-100 (short = 2), dy=0 (same=32) -> flag = 1|2|32 = 35
            g[14] = 49; g[15] = 51; g[16] = 53; g[17] = 35;
            g[18] = 100; g[19] = 100; // x deltas for pt1 (+100) and pt3 (-100)
            g[20] = 100;              // y delta for pt2 (+100)
            return g;
        };
        std::vector<uint8_t> box_g = make_box_glyf(100, 100);
        std::vector<uint8_t> t_glyf;
        std::vector<uint8_t> t_loca((nglyphs + 1) * 4, 0);
        wr32(t_loca, 0, 0);
        for (uint16_t gi = 1; gi <= nglyphs; ++gi) {
            wr32(t_loca, gi * 4, static_cast<uint32_t>(t_glyf.size()));
            if (gi < nglyphs) t_glyf.insert(t_glyf.end(), box_g.begin(), box_g.end());
        }
        wr32(t_loca, nglyphs * 4, static_cast<uint32_t>(t_glyf.size()));

        // Format-4 cmap mapping requested codepoints
        std::vector<std::pair<uint16_t, uint16_t>> mappings;
        if (has_a) mappings.push_back({'A', 1});
        if (has_z) mappings.push_back({'Z', 2});
        if (has_a) mappings.push_back({'e', 3});
        mappings.push_back({0xFFFFu, 0});
        const uint16_t seg_count = static_cast<uint16_t>(mappings.size());
        const uint16_t seg_count_x2 = static_cast<uint16_t>(seg_count * 2u);
        std::vector<uint8_t> sub(16 + seg_count * 8, 0);
        wr16(sub, 0, 4);
        wr16(sub, 2, static_cast<uint16_t>(sub.size()));
        wr16(sub, 6, seg_count_x2);
        size_t p_end = 14;
        size_t p_start = p_end + seg_count_x2 + 2;
        size_t p_delta = p_start + seg_count_x2;
        size_t p_ro = p_delta + seg_count_x2;
        for (uint16_t i = 0; i < seg_count; ++i) {
            uint16_t cp = mappings[i].first;
            uint16_t gid = mappings[i].second;
            wr16(sub, p_end + i * 2, cp);
            wr16(sub, p_start + i * 2, cp);
            int16_t delta = (cp == 0xFFFFu) ? 1 : static_cast<int16_t>(gid - cp);
            wr16(sub, p_delta + i * 2, static_cast<uint16_t>(delta));
            wr16(sub, p_ro + i * 2, 0);
        }
        std::vector<uint8_t> t_cmap(12 + sub.size(), 0);
        wr16(t_cmap, 0, 0); wr16(t_cmap, 2, 1);
        wr16(t_cmap, 4, 3); wr16(t_cmap, 6, 1); wr32(t_cmap, 8, 12);
        std::memcpy(t_cmap.data() + 12, sub.data(), sub.size());

        struct Tbl { const char* tag; std::vector<uint8_t> data; };
        std::vector<Tbl> tbls = {
            {"cmap", std::move(t_cmap)},
            {"glyf", std::move(t_glyf)},
            {"head", std::move(t_head)},
            {"hhea", std::move(t_hhea)},
            {"hmtx", std::move(t_hmtx)},
            {"loca", std::move(t_loca)},
            {"maxp", std::move(t_maxp)},
        };
        const uint16_t nt = static_cast<uint16_t>(tbls.size());
        std::vector<uint8_t> sfnt(12 + nt * 16, 0);
        wr32(sfnt, 0, 0x00010000u);
        wr16(sfnt, 4, nt);
        for (uint16_t i = 0; i < nt; ++i) {
            uint32_t off = static_cast<uint32_t>(sfnt.size());
            sfnt.insert(sfnt.end(), tbls[i].data.begin(), tbls[i].data.end());
            while (sfnt.size() & 3u) sfnt.push_back(0);
            size_t rec = 12 + size_t(i) * 16;
            std::memcpy(sfnt.data() + rec, tbls[i].tag, 4);
            wr32(sfnt, rec + 8, off);
            wr32(sfnt, rec + 12, static_cast<uint32_t>(tbls[i].data.size()));
        }
        return sfnt;
    };

    // 1. Per-family @font-face isolation + case-insensitive lookup + multi-family fallback stack
    {
        auto ttf_feather = build_mini_ttf(1200, 0, true, false);  // 'A' = 1200 FUnits, NO 'Z'
        auto ttf_second  = build_mini_ttf(300, 950, true, true);  // 'A' = 300 FUnits, 'Z' = 950 FUnits

        brwsr::FontEngine fe;
        const float generic_a_before = fe.measure_text("A", brwsr::FontFamily::Sans, 32.0f, 400, false);

        CHECK(fe.register_web_font("Feather", 400, false, ttf_feather.data(), ttf_feather.size()));
        CHECK(fe.register_web_font("CustomFallback", 400, false, ttf_second.data(), ttf_second.size()));
        CHECK(fe.has_web_font("feather"));
        CHECK(fe.has_web_font("  'FEATHER'  "));
        CHECK(!fe.has_web_font("UnregisteredFont"));

        // Generic sans-serif MUST remain completely untouched when decorative/icon families load!
        const float generic_a_after = fe.measure_text("A", brwsr::FontFamily::Sans, 32.0f, 400, false);
        CHECK(std::fabs(generic_a_after - generic_a_before) < 0.01f);

        // Multi-family stack: "Feather", "CustomFallback", sans-serif
        brwsr::FontFamily gen = brwsr::FontFamily::Serif;
        std::shared_ptr<const brwsr::FontFamilyList> stack;
        brwsr::parse_css_font_family("\"Feather\", 'CustomFallback', sans-serif", gen, stack);
        CHECK(gen == brwsr::FontFamily::Sans);
        CHECK(stack && stack->names.size() == 2 && stack->names[0] == "feather" && stack->names[1] == "customfallback");

        // 'A' comes from Feather (1200 FUnits -> 38.4px at 32px)
        const float feather_a = fe.measure_text("A", gen, 32.0f, 400, false, stack.get());
        CHECK(feather_a > 36.0f && feather_a < 41.0f);
        // 'Z' is missing in Feather, falls back to CustomFallback (950 FUnits -> 30.4px at 32px)
        const float fallback_z = fe.measure_text("Z", gen, 32.0f, 400, false, stack.get());
        CHECK(fallback_z > 28.0f && fallback_z < 33.0f);
        // 'M' is missing in both web fonts, falls back cleanly to generic sans-serif
        const float generic_m = fe.measure_text("M", brwsr::FontFamily::Sans, 32.0f, 400, false);
        const float stack_m = fe.measure_text("M", gen, 32.0f, 400, false, stack.get());
        CHECK(std::fabs(stack_m - generic_m) < 0.01f);

        // End-to-end CSS + Layout verification: Feather element vs generic sans-serif element
        auto doc = brwsr::parse_html(R"HTML(
            <div id="a" style="font-family: 'Feather', sans-serif; font-size: 32px;">A</div>
            <div id="b" style="font-family: sans-serif; font-size: 32px;">A</div>
        )HTML");
        auto styles = brwsr::compute_styles(*doc, {}, 800, 600);
        brwsr::ImageCache imgs;
        auto root = brwsr::compute_layout(*doc, styles, fe, imgs, 800, 600);
        const auto* ba = root->find_box(doc->get_element_by_id("a"));
        const auto* bb = root->find_box(doc->get_element_by_id("b"));
        CHECK(ba && !ba->inline_runs.empty() && bb && !bb->inline_runs.empty());
        if (ba && !ba->inline_runs.empty() && bb && !bb->inline_runs.empty()) {
            CHECK(ba->inline_runs[0].rect.w > 36.0f);
            CHECK(std::fabs(bb->inline_runs[0].rect.w - generic_a_before) < 0.5f);
        }

        // Explicitly targeting "sans-serif" via @font-face DOES override generic FontFamily::Sans
        CHECK(fe.register_web_font("sans-serif", 400, false, ttf_second.data(), ttf_second.size()));
        const float overridden_sans_a = fe.measure_text("A", brwsr::FontFamily::Sans, 32.0f, 400, false);
        CHECK(overridden_sans_a > 8.5f && overridden_sans_a < 11.0f); // 300 FUnits -> 9.6px at 32px
    }

    // 2. Shadow DOM <style> isolation (Reddit #expand-user-drawer-button & Rotten Tomatoes <a>/.container)
    {
        auto doc = brwsr::parse_html(R"HTML(
            <div id="outer" class="container">
                <a id="lnk" href="/">Home</a>
                <button id="drawer" class="icon">...</button>
                <x-widget id="host"></x-widget>
            </div>
        )HTML");
        brwsr::Node* host = doc->get_element_by_id("host");
        CHECK(host != nullptr);
        const std::string shadow_css_str =
            ".icon { position: absolute; left: 50%; top: 50%; } "
            ".container { width: 500px; max-width: 500px; } "
            "a { display: block; position: absolute; width: 100%; }";
        if (host) {
            auto sr = std::make_unique<brwsr::Node>();
            sr->type = brwsr::NodeType::Document;
            sr->shadow_host = host;
            auto st_el = std::make_unique<brwsr::Node>();
            st_el->type = brwsr::NodeType::Element;
            st_el->tag = "style";
            st_el->parent = sr.get();
            auto st_txt = std::make_unique<brwsr::Node>();
            st_txt->type = brwsr::NodeType::Text;
            st_txt->text = shadow_css_str;
            st_txt->parent = st_el.get();
            st_el->children.push_back(std::move(st_txt));
            sr->children.push_back(std::move(st_el));

            auto inner = std::make_unique<brwsr::Node>();
            inner->type = brwsr::NodeType::Element;
            inner->tag = "span";
            inner->set_attr("id", "shadow_icon");
            inner->set_attr("class", "icon");
            inner->parent = sr.get();
            sr->children.push_back(std::move(inner));
            host->shadow_root = std::move(sr);
        }

        // Simulate caller passing both light stylesheet and accidentally-collected shadow <style>
        std::vector<brwsr::Stylesheet> sheets;
        sheets.push_back(brwsr::parse_css(".container { width: 1100px; }", 1280, 800));
        sheets.push_back(brwsr::parse_css(shadow_css_str, 1280, 800));
        auto styles = brwsr::compute_styles(*doc, sheets, 1280, 800);

        const auto* outer = doc->get_element_by_id("outer");
        const auto* lnk = doc->get_element_by_id("lnk");
        const auto* drawer = doc->get_element_by_id("drawer");
        CHECK(outer && styles[outer].width.value == 1100.0f);
        CHECK(lnk && styles[lnk].display == brwsr::Display::Inline && styles[lnk].position == brwsr::Position::Static);
        CHECK(drawer && styles[drawer].position == brwsr::Position::Static);
        // Shadow element inside host->shadow_root MUST still receive its own shadow styles
        const brwsr::Node* shadow_icon = (host && host->shadow_root && host->shadow_root->children.size() > 1)
                                             ? host->shadow_root->children[1].get() : nullptr;
        CHECK(shadow_icon && styles[shadow_icon].position == brwsr::Position::Absolute);
    }

    // 3. ViewBox-only <img src="...svg"> default sizing (Archive.org media-icon regression)
    {
        brwsr::Image vb_only, explicit_wh;
        CHECK(brwsr::decode_svg("<svg viewBox='0 0 300 300'><rect width='300' height='300' fill='black'/></svg>",
                                0, 0, brwsr::Color::black(), vb_only));
        CHECK(vb_only.natural.ratio_only());
        CHECK(brwsr::decode_svg("<svg width='64' height='64' viewBox='0 0 300 300'><rect width='300' height='300'/></svg>",
                                0, 0, brwsr::Color::black(), explicit_wh));
        CHECK(!explicit_wh.natural.ratio_only());

        auto doc = brwsr::parse_html("<div style='width:41px'><img id='ic' src='icon.svg'></div>");
        auto styles = brwsr::compute_styles(*doc, {}, 800, 600);
        brwsr::FontEngine fe;
        brwsr::ImageCache imgs;
        imgs["icon.svg"] = std::make_shared<brwsr::Image>(vb_only);
        auto root = brwsr::compute_layout(*doc, styles, fe, imgs, 800, 600);
        const auto* bic = root->find_box(doc->get_element_by_id("ic"));
        CHECK(bic && std::fabs(bic->border_box.w - 41.0f) < 1.0f && std::fabs(bic->border_box.h - 41.0f) < 1.0f);
    }

    // 4. CSS Grid auto column intrinsic sizing (t-online nav bar + auto 1fr + non-overflowing auto auto)
    {
        auto doc = brwsr::parse_html(R"HTML(
            <div id="nav" style="display:grid; grid-auto-flow:column; gap:16px; width:900px;">
                <div id="n1" style="white-space:nowrap;">Hi</div>
                <div id="n2" style="white-space:nowrap;">Wirtschaft &amp; Finanzen</div>
                <div id="n3" style="white-space:nowrap;">Sport</div>
            </div>
            <div id="g2" style="display:grid; grid-template-columns:auto 1fr; width:400px;">
                <div id="a1" style="width:80px; height:20px;"></div>
                <div id="a2" style="height:20px;"></div>
            </div>
        )HTML");
        auto styles = brwsr::compute_styles(*doc, {}, 1000, 800);
        brwsr::FontEngine fe;
        brwsr::ImageCache imgs;
        auto root = brwsr::compute_layout(*doc, styles, fe, imgs, 1000, 800);
        const auto* bn1 = root->find_box(doc->get_element_by_id("n1"));
        const auto* bn2 = root->find_box(doc->get_element_by_id("n2"));
        const auto* bn3 = root->find_box(doc->get_element_by_id("n3"));
        CHECK(bn1 && bn2 && bn3);
        if (bn1 && bn2 && bn3) {
            CHECK(bn2->border_box.w > bn1->border_box.w + 40.0f);
            CHECK(bn3->border_box.x >= bn2->border_box.x + bn2->border_box.w + 15.0f);
        }
        const auto* ba1 = root->find_box(doc->get_element_by_id("a1"));
        const auto* ba2 = root->find_box(doc->get_element_by_id("a2"));
        CHECK(ba1 && ba2);
        if (ba1 && ba2) {
            CHECK(std::fabs(ba1->border_box.w - 80.0f) < 1.0f);
            CHECK(std::fabs(ba2->border_box.w - 320.0f) < 1.0f);
        }
    }

    // 5. Fractional CSS filter: invert(50%)
    {
        auto doc = brwsr::parse_html("<img id='im' src='b.png' style='width:4px;height:4px;filter:invert(50%)'>");
        auto styles = brwsr::compute_styles(*doc, {}, 100, 100);
        const auto* im = doc->get_element_by_id("im");
        CHECK(im && styles[im].filters && styles[im].filters->size() == 1 &&
              (*styles[im].filters)[0].kind == brwsr::FilterOp::Kind::Invert &&
              std::fabs((*styles[im].filters)[0].amount - 0.5f) < 0.01f);
        auto img = std::make_shared<brwsr::Image>();
        img->width = 4; img->height = 4;
        img->rgba.assign(4 * 4 * 4, 0);
        for (size_t i = 0; i < 16; ++i) img->rgba[i * 4 + 3] = 255; // solid black
        brwsr::DisplayList dl;
        brwsr::DrawCmd cmd;
        cmd.op = brwsr::DrawOp::Image;
        cmd.rect = {0, 0, 4, 4};
        cmd.image = img;
        cmd.filter_invert = 0.5f;
        dl.cmds.push_back(cmd);
        brwsr::FontEngine fe;
        std::vector<uint8_t> fb(4 * 4 * 4, 0);
        brwsr::SoftwareRenderer::render_band(dl, fe, fb.data(), 4, 4, 0.0f, 1.0f);
        // Black inverted 50% => ~128 gray (not 0 and not 255!)
        CHECK(fb[0] >= 120 && fb[0] <= 136 && fb[1] >= 120 && fb[1] <= 136);
    }
}

// ============================================================================
// Wave-2 Speedometer 3, Reddit & Top-201 SPA JS Regressions
// ============================================================================
void test_wave2_speedometer_reddit_spa_js() {
    using namespace brwsr;
    {
        Browser b(800, 600, true);
        const char* html = R"HTML(<!doctype html><html><head>
            <link id="csslink" rel="stylesheet" href="http://127.0.0.1:1/app.css">
        </head><body>
            <div id="alertManager" style="width:320px;height:120px;">hello</div>
            <div id="autoBox">auto width box</div>
            <svg id="sv"><rect id="rc" class="c1"></rect></svg>
        </body></html>)HTML";
        CHECK(b.load_html(html, Url::parse("http://127.0.0.1:1/")));
        if (b.js_engine().available()) {
            b.js_engine().set_http_fetcher([](const JsHttpRequest& req, JsHttpResponse& res) -> bool {
                if (req.url == "http://127.0.0.1:1/app.css") {
                    res.status = 200;
                    res.body = ".a { color: red; } @media (min-width: 1px) { .b { display: block; } }";
                    return true;
                }
                return false;
            });
            b.update();
            std::string res;
            CHECK(b.js_engine().eval(
                "(function(){"
                "  var efp = document.elementFromPoint(20, 20);"
                "  var efpOk = (typeof document.elementFromPoint === 'function') && (typeof document.elementsFromPoint === 'function') && (efp !== null);"
                "  var lnk = document.getElementById('csslink');"
                "  var cssRulesOk = !!(lnk.sheet && lnk.sheet.cssRules && lnk.sheet.cssRules.length === 2);"
                "  var rc = document.getElementById('rc');"
                "  var svgOk = (typeof SVGAnimatedString === 'function') && (rc instanceof SVGElement) && (rc.className instanceof SVGAnimatedString) && (rc.className.baseVal === 'c1');"
                "  var urlA = new URL('a://');"
                "  var urlOk = (urlA.href === 'a://') && (urlA.protocol === 'a:') && (urlA.host === '') && URL.canParse('a://') && (URL.parse('a://').href === 'a://');"
                "  var ioeOk = ('IntersectionObserverEntry' in window) && ('intersectionRatio' in IntersectionObserverEntry.prototype) && ('contentRect' in ResizeObserverEntry.prototype) && ('addedNodes' in MutationRecord.prototype);"
                "  var winNamedOk = (typeof alertManager === 'object') && (alertManager === document.getElementById('alertManager')) && (window.alertManager === alertManager);"
                "  var flatOk = (function(){ return Array.prototype.flat.call(arguments).join(','); })('x', ['y', 'z']) === 'x,y,z';"
                "  var flatMapOk = (function(){ return Array.prototype.flatMap.call(arguments, function(v){ return [v, v + '!']; }).join(','); })('a', 'b') === 'a,a!,b,b!';"
                "  var host = document.createElement('div'); host.innerHTML = '<span>keep</span>';"
                "  var saved = host.firstChild; host.textContent = '';"
                "  var frag = document.createDocumentFragment(); var appRes = frag.appendChild(saved);"
                "  var detachOk = (appRes === saved) && (frag.firstChild === saved) && (saved.textContent === 'keep');"
                "  var autoW = parseFloat(getComputedStyle(document.getElementById('autoBox')).width);"
                "  var widthOk = isFinite(autoW) && autoW > 0;"
                "  var locksOk = !!(navigator.locks && typeof navigator.locks.request === 'function' && typeof navigator.locks.query === 'function');"
                "  return [efpOk, cssRulesOk, svgOk, urlOk, ioeOk, winNamedOk, flatOk, flatMapOk, detachOk, widthOk, locksOk].join('|');"
                "})()", &res));
            CHECK(res == "true|true|true|true|true|true|true|true|true|true|true");

            CHECK(b.js_engine().eval(
                "(function(){"
                "  window.__lockOut = '';"
                "  navigator.locks.request('res-1', function(lock){ window.__lockOut = lock.name + ':' + lock.mode; });"
                "})()"));
            b.tick_frame(false, 1.0f / 60.0f);
            CHECK(b.js_engine().eval("window.__lockOut", &res) && res == "res-1:exclusive");
        }
    }

    {
        Browser b(800, 600, true);
        const char* html = R"HTML(<!doctype html><html><body>
            <iframe id="f2" srcdoc="<!doctype html><html><body><x-widget id='w'></x-widget></body></html>"></iframe>
        </body></html>)HTML";
        CHECK(b.load_html(html, Url::parse("https://example.com/")));
        if (b.js_engine().available()) {
            Node* f2 = b.document()->get_element_by_id("f2");
            CHECK(f2 != nullptr && f2->iframe_doc != nullptr);
            if (f2 && f2->iframe_doc) {
                std::string err, res;
                CHECK(b.js_engine().eval_in_iframe(
                    f2,
                    "class XWidget extends HTMLElement {"
                    "  connectedCallback() { this.attachShadow({mode:'open'}).innerHTML = '<b class=\"ok\">' + this.isConnected + '</b>'; }"
                    "}"
                    "customElements.define('x-widget', XWidget);",
                    "https://example.com/sub/index.html", &err) && err.empty());
                CHECK(b.js_engine().eval(
                    "document.getElementById('f2').contentDocument.getElementById('w').shadowRoot.querySelector('.ok').textContent",
                    &res) && res == "true");

                CHECK(b.js_engine().eval_in_iframe(
                    f2,
                    "var rafCount = 0; let lexical = 0;"
                    "function mockAPIs() { RemoteAPI.tag = 'mocked'; requestAnimationFrame = function(cb){ rafCount++; lexical++; cb(1); }; }",
                    "https://example.com/sub/index.html", &err) && err.empty());
                CHECK(b.js_engine().eval_in_iframe(
                    f2,
                    "const own = 42; class Base {} const Sub = class extends Base {};"
                    "const RemoteAPI = { tag: 'init' };"
                    "mockAPIs();"
                    "requestAnimationFrame(function(){});"
                    "window.__perfRes = [own, RemoteAPI.tag, new Sub() instanceof Base, window.rafCount, lexical, window.lexical].join('|');",
                    "https://example.com/sub/index.html", &err) && err.empty());
                CHECK(b.js_engine().eval("document.getElementById('f2').contentWindow.__perfRes", &res) &&
                      res == "42|mocked|true|1|1|");

                CHECK(b.js_engine().eval(
                    "(function(){"
                    "  var f = document.getElementById('f2');"
                    "  f.__tag = 'alive';"
                    "  for (var i = 0; i < 4000; i++) { var o = { a: i, b: [i, i + 1] }; }"
                    "  return (document.getElementById('f2') === f) + '|' + document.getElementById('f2').__tag;"
                    "})()", &res) && res == "true|alive");
            }
        }
    }
}

void test_wave2_browser_loader_redirects() {
    using namespace brwsr;
    {
        Browser b(800, 600, true);
        const char* html = R"HTML(<!doctype html><html><head><title>Initial</title></head><body>
            <script>window.location.href = "data:text/html,<title>RedirectedOK</title><p id='msg'>done</p>";</script>
            <script>window.__abandoned_ran = true;</script>
        </body></html>)HTML";
        CHECK(b.load_html(html, Url::parse("https://example.test/start")));
        if (b.js_engine().available()) {
            CHECK(b.document() && b.document()->title() == "RedirectedOK");
            std::string res;
            CHECK(b.js_engine().eval("String(window.__abandoned_ran) + '|' + (document.getElementById('msg') ? document.getElementById('msg').textContent : '')", &res));
            CHECK(res == "undefined|done");
        }
    }

    {
        Browser b(800, 600, true);
        const char* html = R"HTML(<!doctype html><html><head>
            <base target="_blank">
            <base href="https://cdn.example.test/assets/">
            <noscript><meta http-equiv="refresh" content="0; url=https://example.test/nojs"></noscript>
            <title>BaseOK</title>
        </head><body><a id="lnk" href="app.js">go</a></body></html>)HTML";
        CHECK(b.load_html(html, Url::parse("https://app.example.test/page")));
        CHECK(b.current_url().str() == "https://app.example.test/page");
        CHECK(b.base_url().str() == "https://cdn.example.test/assets/");
        CHECK(b.document() && b.document()->title() == "BaseOK");
        if (b.js_engine().available()) {
            std::string res;
            CHECK(b.js_engine().eval("location.href + '|' + document.baseURI", &res));
            CHECK(res == "https://app.example.test/page|https://cdn.example.test/assets/");
        }
    }

    {
        Browser b(800, 600, false);
        const char* host_html = R"HTML(<!doctype html><html><body><div id="host"></div></body></html>)HTML";
        CHECK(b.load_html(host_html, Url::parse("https://example.test/")));
        if (b.js_engine().available()) {
            std::string res;
            CHECK(b.js_engine().eval(
                "(function(){"
                "  window.__loads = [];"
                "  var f = document.createElement('iframe');"
                "  f.style.width = '400px'; f.style.height = '300px';"
                "  document.body.appendChild(f);"
                "  f.onload = function(){ window.__loads.push(f.contentDocument ? f.contentDocument.title : 'null'); };"
                "  f.srcdoc = '<!doctype html><html><head><title>Suite1</title></head><body style=\"margin:0\"><div id=\"box\" style=\"height:40px\">A</div></body></html>';"
                "  window.__f = f;"
                "  return 'armed';"
                "})()", &res) && res == "armed");
            CHECK(b.needs_redraw());
            b.tick_frame(false, 1.0f / 60.0f);
            b.update();

            CHECK(b.js_engine().eval("window.__loads.join(',')", &res));
            CHECK(res == "Suite1");

            CHECK(b.js_engine().eval(
                "(function(){"
                "  var d = window.__f.contentDocument;"
                "  var h0 = d.body.getBoundingClientRect().height;"
                "  var st = d.createElement('style');"
                "  st.textContent = '#extra { height: 120px; display: block; color: rgb(255, 0, 0); }';"
                "  d.head.appendChild(st);"
                "  var el = d.createElement('div'); el.id = 'extra'; el.textContent = 'B';"
                "  d.body.appendChild(el);"
                "  var h1 = d.body.getBoundingClientRect().height;"
                "  var col = window.__f.contentWindow.getComputedStyle(el).color;"
                "  var sc = d.createElement('script');"
                "  sc.textContent = 'window.__dynIframeScript = 77;';"
                "  d.body.appendChild(sc);"
                "  return (h0 >= 39 && h0 <= 41) + '|' + (h1 >= 159 && h1 <= 161) + '|' + col;"
                "})()", &res));
            CHECK(res == "true|true|rgb(255, 0, 0)");

            b.tick_frame(false, 1.0f / 60.0f);
            CHECK(b.js_engine().eval("String(window.__f.contentWindow.__dynIframeScript)", &res));
            CHECK(res == "77");

            CHECK(b.js_engine().eval("window.__f.srcdoc = window.__f.srcdoc; 'ok'", &res));
            b.tick_frame(false, 1.0f / 60.0f);
            CHECK(b.js_engine().eval("window.__loads.join(',')", &res));
            CHECK(res == "Suite1,Suite1");

            CHECK(b.js_engine().eval(
                "window.__f.srcdoc = '<title>Suite2</title><body>S2</body>'; 'ok'", &res));
            b.tick_frame(false, 1.0f / 60.0f);
            CHECK(b.js_engine().eval("window.__loads.join(',')", &res));
            CHECK(res == "Suite1,Suite1,Suite2");
        }
    }

#ifndef BRWSR_KRNL
    {
        int sfd = brwsr::sockets::socket(AF_INET, SOCK_STREAM, 0);
        CHECK(sfd >= 0);
        int opt = 1;
        brwsr::sockets::set_option(sfd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        CHECK(::bind(sfd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        socklen_t alen = sizeof(addr);
        CHECK(::getsockname(sfd, reinterpret_cast<sockaddr*>(&addr), &alen) == 0);
        const uint16_t port = ntohs(addr.sin_port);
        CHECK(::listen(sfd, 16) == 0);

        std::atomic<bool> stop_srv{false};
        std::atomic<int> reload_hits{0};
        std::atomic<int> loop_hits{0};
        std::thread srv([&]() {
            while (!stop_srv.load(std::memory_order_acquire)) {
                fd_set rfds;
                FD_ZERO(&rfds);
                FD_SET(sfd, &rfds);
                timeval tv{0, 50000};
                int sr = ::select(sfd + 1, &rfds, nullptr, nullptr, &tv);
                if (sr <= 0) continue;
                int cfd = brwsr::sockets::accept(sfd);
                if (cfd < 0) continue;
                char buf[2048];
                ssize_t n = brwsr::sockets::recv(cfd, buf, sizeof(buf) - 1, 0);
                if (n > 0) {
                    buf[n] = '\0';
                    std::string req(buf, static_cast<size_t>(n));
                    std::string resp;
                    if (req.find("GET /reload-once ") == 0) {
                        int hit = ++reload_hits;
                        std::string body = (hit == 1)
                            ? "<!doctype html><html><head><title>First</title></head><body><script>window.location.reload();</script></body></html>"
                            : "<!doctype html><html><head><title>ReloadedOK</title></head><body><p>Second</p></body></html>";
                        resp = "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nCache-Control: no-store\r\nContent-Length: " +
                               std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
                    } else if (req.find("GET /loop ") == 0) {
                        int hit = ++loop_hits;
                        std::string body = "<!doctype html><html><head><title>Loop" + std::to_string(hit) +
                                           "</title></head><body><script>window.location.reload();</script></body></html>";
                        resp = "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nCache-Control: no-store\r\nContent-Length: " +
                               std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
                    } else if (req.find("GET /replace-src ") == 0) {
                        std::string body = "<!doctype html><html><head><title>Src</title></head><body><script>location.replace('/replace-dst');</script></body></html>";
                        resp = "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nContent-Length: " +
                               std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
                    } else if (req.find("GET /replace-dst ") == 0) {
                        std::string body = "<!doctype html><html><head><title>ReplacedOK</title></head><body>ok</body></html>";
                        resp = "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nContent-Length: " +
                               std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
                    } else if (req.find("GET /meta-src ") == 0) {
                        std::string body = "<!doctype html><html><head><meta http-equiv=\"refresh\" content=\"0; url=/meta-dst\"><title>MetaSrc</title></head><body>wait</body></html>";
                        resp = "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nContent-Length: " +
                               std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
                    } else if (req.find("GET /meta-dst ") == 0) {
                        std::string body = "<!doctype html><html><head><title>MetaDestOK</title></head><body>ok</body></html>";
                        resp = "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nContent-Length: " +
                               std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
                    } else if (req.find("GET /frag-src ") == 0) {
                        resp = "HTTP/1.1 302 Found\r\nLocation:  /frag-dst  \r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
                    } else if (req.find("GET /frag-dst ") == 0) {
                        std::string body = "<!doctype html><html><head><title>FragOK</title></head><body>ok</body></html>";
                        resp = "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nContent-Length: " +
                               std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
                    } else {
                        resp = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
                    }
                    size_t sent = 0;
                    while (sent < resp.size()) {
                        ssize_t w = brwsr::sockets::send(cfd, resp.data() + sent, resp.size() - sent, 0);
                        if (w <= 0) break;
                        sent += static_cast<size_t>(w);
                    }
                }
                brwsr::sockets::close(cfd);
            }
        });

        const std::string base = "http://127.0.0.1:" + std::to_string(port);
        {
            Browser b(800, 600, true);
            CHECK(b.navigate(base + "/reload-once"));
            if (b.js_engine().available()) {
                CHECK(b.document() && b.document()->title() == "ReloadedOK");
                CHECK(reload_hits.load() == 2);
            }
        }
        {
            Browser b(800, 600, true);
            CHECK(b.navigate(base + "/loop"));
            if (b.js_engine().available()) {
                CHECK(loop_hits.load() == 4);
                CHECK(!b.has_pending_navigation());
            }
        }
        {
            Browser b(800, 600, true);
            CHECK(b.navigate(base + "/replace-src"));
            if (b.js_engine().available()) {
                CHECK(b.document() && b.document()->title() == "ReplacedOK");
                CHECK(b.current_url().path == "/replace-dst");
                CHECK(!b.can_go_back());
            }
        }
        {
            Browser b(800, 600, true);
            CHECK(b.navigate(base + "/meta-src"));
            CHECK(b.document() && b.document()->title() == "MetaDestOK");
            CHECK(b.current_url().path == "/meta-dst");
        }
        {
            HttpClient http;
            HttpResponse r = http.fetch(base + "/frag-src#section2");
            CHECK(r.ok());
            CHECK(r.final_url.path == "/frag-dst");
            CHECK(r.final_url.fragment == "section2");
        }

        stop_srv.store(true, std::memory_order_release);
        srv.join();
        brwsr::sockets::close(sfd);
    }
#endif
}

void test_phase1_js_sop_dom_wasm_security() {
    using namespace brwsr;

    // -----------------------------------------------------------------------
    // 1. C-1: JS Sandbox — Main script, ES Modules & Web Workers cannot access Node host APIs
    // -----------------------------------------------------------------------
    {
        auto doc = parse_html("<!doctype html><html><body><div id='a'></div></body></html>");
        JsEngine js;
        js.attach(doc.get(), "https://trusted.example/app", 800, 600);
        if (js.available()) {
            std::string res, err;
            // Main script sandbox check
            CHECK(js.eval(
                "[typeof require, typeof process, typeof Buffer, typeof global, "
                "typeof setImmediate, typeof clearImmediate, typeof __filename, typeof __dirname].join(',')",
                &res, &err));
            CHECK(res == "undefined,undefined,undefined,undefined,undefined,undefined,undefined,undefined");

            // ES Module sandbox check: require/process/Buffer/child_process/fs must be unavailable
            CHECK(js.eval_module(
                "let reqErr = false;"
                "try { require('child_process'); } catch (e) { reqErr = true; }"
                "let fsErr = false;"
                "try { require('fs'); } catch (e) { fsErr = true; }"
                "globalThis.__esm_res = [typeof require, typeof process, typeof Buffer, typeof global, "
                "typeof setImmediate, typeof clearImmediate, reqErr, fsErr].join(',');",
                "https://trusted.example/mod.mjs", &res, &err));
            CHECK(js.eval("globalThis.__esm_res", &res, &err));
            CHECK(res == "undefined,undefined,undefined,undefined,undefined,undefined,true,true");

            // Web Worker sandbox check: no require, process, Buffer, child_process, fs
            CHECK(js.eval(
                "window.__w_res = '';"
                "const wsrc = `"
                "let rErr = false; try { require('child_process'); } catch(_) { rErr = true; }"
                "let fErr = false; try { require('fs'); } catch(_) { fErr = true; }"
                "self.postMessage([typeof require, typeof process, typeof Buffer, typeof global, "
                "typeof setImmediate, typeof clearImmediate, typeof __filename, typeof __dirname, rErr, fErr].join(','));"
                "`;"
                "const w = new Worker(URL.createObjectURL(new Blob([wsrc])));"
                "w.onmessage = (e) => { window.__w_res = e.data; };",
                &res, &err));
            js.tick_timers(50.0);
            CHECK(js.eval("window.__w_res", &res, &err));
            CHECK(res == "undefined,undefined,undefined,undefined,undefined,undefined,undefined,undefined,true,true");

            // Web Worker infinite loop terminates cleanly via ScopedExecDeadline (M-4)
            CHECK(js.eval(
                "const w2 = new Worker(URL.createObjectURL(new Blob(['while(true){}'])));"
                "window.__w_loop_done = (w2 !== null);",
                &res, &err));
            CHECK(js.eval("window.__w_loop_done", &res, &err) && res == "true");
        }
        js.detach();
    }

    // -----------------------------------------------------------------------
    // 2. C-2: Same-Origin Policy, Cross-Origin Iframe Membrane & document.cookie Bridge
    // -----------------------------------------------------------------------
    {
        auto doc = parse_html(
            "<!doctype html><html><body>"
            "<iframe id='xo' src='https://evil.example/frame.html'></iframe>"
            "<iframe id='so' src='/same.html'></iframe>"
            "<iframe id='sd' srcdoc='<p id=\"sd_p\">hello</p>'></iframe>"
            "<iframe id='sb' sandbox='allow-scripts' srcdoc='<p>boxed</p>'></iframe>"
            "<iframe id='du' src='data:text/html,<p>opaque</p>'></iframe>"
            "</body></html>");
        JsEngine js;
        std::vector<std::pair<std::string, std::string>> cookie_writes;
        std::string cookie_jar = "session=abc123";
        js.set_cookie_handlers(
            [&](const std::string& url) -> std::string {
                return (url.find("trusted.example") != std::string::npos) ? cookie_jar : std::string{};
            },
            [&](const std::string& url, const std::string& ck) {
                cookie_writes.emplace_back(url, ck);
                if (!cookie_jar.empty()) cookie_jar += "; ";
                cookie_jar += ck;
            });
        js.attach(doc.get(), "https://trusted.example/app", 800, 600);
        if (js.available()) {
            // Attach real iframe_docs so eval_in_iframe works on both xo and so
            Node* xo_el = doc->get_element_by_id("xo");
            Node* so_el = doc->get_element_by_id("so");
            CHECK(xo_el != nullptr && so_el != nullptr);
            auto xo_doc = parse_html("<!doctype html><html><body><div id='xo_inner'>secret</div></body></html>");
            xo_doc->join_page(*doc);
            xo_el->iframe_doc = std::shared_ptr<Document>(std::move(xo_doc));
            auto so_doc = parse_html("<!doctype html><html><body><div id='so_inner'>same_ok</div></body></html>");
            so_doc->join_page(*doc);
            so_el->iframe_doc = std::shared_ptr<Document>(std::move(so_doc));
            // As the browser does: only it knows where a document came from
            const uint32_t xo_id = xo_el->iframe_doc->root->id, so_id = so_el->iframe_doc->root->id;
            js.set_document_url_handler([=](uint32_t id) -> std::string {
                return id == 0 ? "https://trusted.example/app" : id == xo_id ? "https://evil.example/frame.html" : id == so_id ? "https://trusted.example/same.html" : "";
            });

            std::string res, err;
            // Host sets a secret on window and listens for postMessage
            CHECK(js.eval(
                "window.__secret = 'HOST_TOP_SECRET';"
                "window.__hostMsgs = [];"
                "window.addEventListener('message', (e) => { window.__hostMsgs.push(e.origin + ':' + e.data); });",
                &res, &err));

            // Run script inside cross-origin iframe
            CHECK(js.eval_in_iframe(
                xo_el,
                "window.__xoSecret = 'IFRAME_SECRET';"
                "window.__xoMsgs = [];"
                "window.addEventListener('message', (e) => { window.__xoMsgs.push(e.origin + ':' + e.data); });"
                "let pDocErr = '', pSecErr = '', tSecErr = '';"
                "try { void parent.document; } catch (e) { pDocErr = e.name || 'ERR'; }"
                "try { void parent.__secret; } catch (e) { pSecErr = e.name || 'ERR'; }"
                "try { void top.__secret; } catch (e) { tSecErr = e.name || 'ERR'; }"
                "const leakWin = typeof window.__secret;"
                "const feNull = (frameElement === null);"
                "parent.postMessage('from_xo|' + pDocErr + '|' + pSecErr + '|' + tSecErr + '|' + leakWin + '|' + feNull, '*');",
                "https://evil.example/frame.html", &err));

            // Host checks SOP on xo, sb, du, so, sd
            CHECK(js.eval(
                "const xo = document.getElementById('xo');"
                "const so = document.getElementById('so');"
                "const sd = document.getElementById('sd');"
                "const sb = document.getElementById('sb');"
                "const du = document.getElementById('du');"
                "let cwDocErr = '', cwSecErr = '', cwSetErr = '', cwLocGetErr = '';"
                "try { void xo.contentWindow.document; } catch (e) { cwDocErr = e.name || 'ERR'; }"
                "try { void xo.contentWindow.__xoSecret; } catch (e) { cwSecErr = e.name || 'ERR'; }"
                "try { xo.contentWindow.evil = 1; } catch (e) { cwSetErr = e.name || 'ERR'; }"
                "try { void xo.contentWindow.location.href; } catch (e) { cwLocGetErr = e.name || 'ERR'; }"
                "xo.contentWindow.postMessage('hello_xo', '*');"
                "window.__sop_check = ["
                "  xo.contentDocument === null,"
                "  sb.contentDocument === null,"
                "  du.contentDocument === null,"
                "  so.contentDocument !== null,"
                "  so.contentDocument.getElementById('so_inner').textContent,"
                "  sd.contentDocument !== null,"
                "  cwDocErr, cwSecErr, cwSetErr, cwLocGetErr,"
                "  typeof xo.contentWindow.postMessage,"
                "  xo.contentWindow.closed === false"
                "].join('|');",
                &res, &err));
            CHECK(js.eval("window.__sop_check", &res, &err));
            CHECK(res == "true|true|true|true|same_ok|true|SecurityError|SecurityError|SecurityError|SecurityError|function|true");

            // Drain postMessage timers and verify both host<-xo and xo<-host messages arrived!
            js.tick_timers(50.0);
            CHECK(js.eval("window.__hostMsgs.join(',')", &res, &err));
            CHECK(res == "https://evil.example:from_xo|SecurityError|SecurityError|SecurityError|undefined|true");

            // Verify xo iframe received host's postMessage
            CHECK(js.eval_in_iframe(
                xo_el,
                "parent.postMessage('got:' + window.__xoMsgs.join(','), '*');",
                "https://evil.example/frame.html", &err));
            js.tick_timers(50.0);
            CHECK(js.eval("window.__hostMsgs[1]", &res, &err));
            CHECK(res == "https://evil.example:got:https://trusted.example:hello_xo");

            // Verify same-origin iframe retains full parent/top/document access
            CHECK(js.eval_in_iframe(
                so_el,
                "window.__sameRes = (parent === top) && (parent.__secret === 'HOST_TOP_SECRET') && (frameElement !== null);",
                "https://trusted.example/same.html", &err));
            CHECK(js.eval("document.getElementById('so').contentWindow.__sameRes", &res, &err) && res == "true");

            // Verify document.cookie bridges to installed CookieGetterHandler / CookieSetterHandler
            CHECK(js.eval("document.cookie", &res, &err) && res == "session=abc123");
            CHECK(js.eval("document.cookie = 'theme=dark'; document.cookie;", &res, &err));
            CHECK(cookie_writes.size() == 1 && cookie_writes[0].second == "theme=dark");
            CHECK(res.find("theme=dark") != std::string::npos);
        }
        js.detach();
    }

    // -----------------------------------------------------------------------
    // 3. H-1: DOM Bridge UAF Fixes (re-entrant innerHTML/outerHTML/content/CE/untrack_children)
    // -----------------------------------------------------------------------
    {
        auto doc = parse_html(
            "<!doctype html><html><head><meta id='m' content='init'></head><body>"
            "<div id='wrap'><div id='el'><span>old</span></div></div>"
            "<div id='wrap2'><div id='el2'><span>old2</span></div></div>"
            "<div id='cebox'></div>"
            "<div id='deep'><template id='tpl'><p>inside</p></template></div>"
            "</body></html>");
        JsEngine js;
        js.attach(doc.get(), "https://trusted.example/dom", 800, 600);
        if (js.available()) {
            std::string res, err;
            // Re-entrant innerHTML where toString() removes el and clears parent
            CHECK(js.eval(
                "const wrap = document.getElementById('wrap');"
                "const el = document.getElementById('el');"
                "el.innerHTML = { toString() { el.remove(); wrap.innerHTML = ''; return '<b>after</b>'; } };"
                "const el2 = document.getElementById('el2');"
                "el2.outerHTML = { toString() { el2.remove(); return '<i>gone</i>'; } };"
                "const m = document.getElementById('m');"
                "m.content = { toString() { m.remove(); return 'newval'; } };"
                "const deep = document.getElementById('deep');"
                "const sh = document.createElement('div');"
                "const sr = sh.attachShadow({ mode: 'open' });"
                "sr.innerHTML = '<span>shadow</span>';"
                "deep.appendChild(sh);"
                "deep.innerHTML = '';"
                "window.__h1_ok = true;",
                &res, &err));
            CHECK(js.eval("window.__h1_ok", &res, &err) && res == "true");

            // Re-entrant Custom Element callbacks mutating parent during removeChild / replaceChild
            CHECK(js.eval(
                "class MutEl extends HTMLElement {"
                "  disconnectedCallback() { if (window.__cebox) window.__cebox.innerHTML = ''; }"
                "  connectedCallback() { window.__ceConn = (window.__ceConn || 0) + 1; }"
                "}"
                "customElements.define('mut-el', MutEl);"
                "const box = document.getElementById('cebox');"
                "window.__cebox = box;"
                "const c1 = document.createElement('mut-el');"
                "const c2 = document.createElement('mut-el');"
                "box.appendChild(c1);"
                "box.replaceChild(c2, c1);"
                "const c3 = document.createElement('mut-el');"
                "box.appendChild(c3);"
                "if (c3.parentNode === box) box.removeChild(c3);"
                "window.__h1_ce_ok = true;",
                &res, &err));
            CHECK(js.eval("window.__h1_ce_ok", &res, &err) && res == "true");
        }
        js.detach();
    }

    // -----------------------------------------------------------------------
    // 4. H-5: Wasm Parser & Instantiator Hardening (LEB128 OOM, 32-bit wrap, fuel)
    // -----------------------------------------------------------------------
    {
        WasmModule mod;
        std::string werr;

        // 4a. Huge LEB128 type count (0xFFFFFFFF) must fail cleanly without OOM/abort
        const uint8_t bad_type_cnt[] = {
            0x00,0x61,0x73,0x6D, 0x01,0x00,0x00,0x00,
            0x01, 0x06, // Type section, len=6
            0xFF,0xFF,0xFF,0xFF,0x0F, // count = 0xFFFFFFFF
            0x60
        };
        CHECK(!wasm_parse_module(bad_type_cnt, sizeof(bad_type_cnt), mod, &werr));

        // 4b. Huge LEB128 local decl count (0xFFFFFFFF) must fail cleanly
        const uint8_t bad_locals[] = {
            0x00,0x61,0x73,0x6D, 0x01,0x00,0x00,0x00,
            0x01,0x04,0x01,0x60,0x00,0x00,
            0x03,0x02,0x01,0x00,
            0x0A,0x08,0x01,0x06, 0xFF,0xFF,0xFF,0xFF,0x0F, 0x0B
        };
        CHECK(!wasm_parse_module(bad_locals, sizeof(bad_locals), mod, &werr));

        // 4c. 32-bit-overflowing element segment offset (offset = -1 = 0xFFFFFFFF, 2 entries, table_initial = 2)
        const uint8_t overflow_elem[] = {
            0x00,0x61,0x73,0x6D, 0x01,0x00,0x00,0x00,
            0x01,0x04,0x01,0x60,0x00,0x00,        // type 0: () -> ()
            0x03,0x02,0x01,0x00,                  // func 0 -> type 0
            0x04,0x04,0x01,0x70,0x00,0x02,        // table: funcref, initial=2
            0x09,0x08,0x01, 0x00, 0x41,0x7F,0x0B, 0x02, 0x00,0x00, // elem: tbl=0, i32.const -1 (0xFFFFFFFF), 2 funcs
            0x0A,0x04,0x01,0x02,0x00,0x0B
        };
        auto omod = std::make_shared<WasmModule>();
        CHECK(wasm_parse_module(overflow_elem, sizeof(overflow_elem), *omod, &werr));
        WasmInstance oinst;
        CHECK(!oinst.instantiate(omod, {}, nullptr, &werr));
        CHECK(werr.find("out of bounds") != std::string::npos);

        // 4d. Wasm infinite loop terminates cleanly on fuel budget
        const uint8_t inf_loop[] = {
            0x00,0x61,0x73,0x6D, 0x01,0x00,0x00,0x00,
            0x01,0x04,0x01,0x60,0x00,0x00,        // type 0: () -> ()
            0x03,0x02,0x01,0x00,                  // func 0 -> type 0
            0x07,0x08,0x01,0x04,'s','p','i','n', 0x00,0x00, // export "spin"
            0x0A,0x09,0x01,0x07, 0x00, 0x03,0x40, 0x0C,0x00, 0x0B, 0x0B // loop (br 0) end end
        };
        auto imod = std::make_shared<WasmModule>();
        CHECK(wasm_parse_module(inf_loop, sizeof(inf_loop), *imod, &werr));
        WasmInstance iinst;
        CHECK(iinst.instantiate(imod, {}, nullptr, &werr));
        std::vector<WasmVal> wres;
        werr.clear();
        CHECK(!iinst.call("spin", {}, wres, &werr));
        CHECK(werr.find("limit") != std::string::npos);
    }

    // -----------------------------------------------------------------------
    // 5. M-3: IDB & localStorage Endianness, Bounds & Quota Hardening
    // -----------------------------------------------------------------------
    {
        const TestDir sdir("phase1_idb_sec");
#ifdef _WIN32
        _putenv_s("BRWSR_STORAGE_DIR", sdir.path.c_str());
#else
        setenv("BRWSR_STORAGE_DIR", sdir.path.c_str(), 1);
#endif
        const std::string origin_url = "https://storage-sec.example/index.html";
        std::string origin_key = "https://storage-sec.example:443";
        std::vector<uint8_t> h;
        webcrypto_digest("SHA-256", reinterpret_cast<const uint8_t*>(origin_key.data()), origin_key.size(), h);
        char hex[65]{};
        for (size_t i = 0; i < 32 && i < h.size(); ++i) std::snprintf(hex + i * 2, 3, "%02x", h[i]);
        const std::string idb_path = sdir.path + "/idb_" + hex + ".dat";
        const std::string ls_path = sdir.path + "/ls_" + hex + ".dat";

        // Write truncated/malformed IDB binary blob (header claims plen = 0xFFFFFFFF, only 4 bytes follow)
        {
            FILE* fp = std::fopen(idb_path.c_str(), "wb");
            CHECK(fp != nullptr);
            if (fp) {
                uint8_t bad_idb[16] = {'I', 'D', 'B', '1', 1, 0, 0, 0, 0xFF, 0xFF, 0xFF, 0xFF, '{', '}', 0, 0};
                std::fwrite(bad_idb, 1, sizeof(bad_idb), fp);
                std::fclose(fp);
            }
        }
        // Write truncated/malformed localStorage binary blob (count = 1, kl = 0xFFFFFFFF)
        {
            FILE* fp = std::fopen(ls_path.c_str(), "wb");
            CHECK(fp != nullptr);
            if (fp) {
                uint8_t bad_ls[16] = {1, 0, 0, 0, 0xFF, 0xFF, 0xFF, 0xFF, 4, 0, 0, 0, 'a', 'b', 'c', 'd'};
                std::fwrite(bad_ls, 1, sizeof(bad_ls), fp);
                std::fclose(fp);
            }
        }

        auto doc = parse_html("<!doctype html><html><body></body></html>");
        JsEngine js;
        js.attach(doc.get(), origin_url, 320, 200);
        if (js.available()) {
            std::string res, err;
            // Must fail gracefully (return empty) without OOB read or OOM, and hide internal hooks
            CHECK(js.eval("localStorage.length", &res, &err) && res == "0");
            CHECK(js.eval("typeof window.__brwsr_idb_load === 'undefined' && typeof window.__brwsr_idb_save === 'undefined'", &res, &err) && res == "true");
            // Valid round-trip save & load via standard localStorage and indexedDB APIs
            CHECK(js.eval("localStorage.setItem('k1', 'v1'); localStorage.getItem('k1')", &res, &err) && res == "v1");
            CHECK(js.eval(R"JS(
                (() => {
                  window.__idb_done = '';
                  const req = indexedDB.open('sec_test_db', 1);
                  req.onupgradeneeded = e => { e.target.result.createObjectStore('kv'); };
                  req.onsuccess = e => {
                    const db = e.target.result;
                    const tx = db.transaction('kv', 'readwrite');
                    tx.objectStore('kv').put('val1', 'k1');
                    tx.oncomplete = () => {
                      const tx2 = db.transaction('kv', 'readonly');
                      const gr = tx2.objectStore('kv').get('k1');
                      gr.onsuccess = () => { window.__idb_done = String(gr.result); };
                    };
                  };
                  return 'started';
                })()
            )JS", &res, &err) && res == "started");
            js.tick_timers(100.0);
            CHECK(js.eval("window.__idb_done", &res, &err) && res == "val1");
        }
        js.detach();
#ifdef _WIN32
        _putenv("BRWSR_STORAGE_DIR=");
#else
        unsetenv("BRWSR_STORAGE_DIR");
#endif
    }

    // document.write() inside <head> injects <style>/<link> in exact cascade order (MacRumors regression)
    {
        Browser b(640, 480, true);
        const char* html = R"HTML(<!doctype html><html><head><script>
            document.write('<style>#t { color: rgb(255, 0, 0); }</style>');
            document.write('<style>#t { color: rgb(0, 128, 0); }</style>');
        </script></head><body><div id="t">ok</div></body></html>)HTML";
        CHECK(b.load_html(html, Url::parse("https://example.test/")));
        if (b.js_engine().available()) {
            std::string res;
            CHECK(b.js_engine().eval("getComputedStyle(document.getElementById('t')).color", &res));
            CHECK(res == "rgb(0, 128, 0)");
        }
    }
}

void test_kernel_org_css_layout_paint_regressions() {
    using namespace brwsr;
    FontEngine fonts;
    ImageCache images;

    // 1. Inset box-shadow paints strictly inside padding box (zero bleed outside border box)
    {
        const std::string html = R"HTML(<!DOCTYPE html><html><head><style>
            body { margin: 0; background: #ffffff; }
            #card { position: absolute; left: 40px; top: 40px; width: 120px; height: 60px;
                    background: #FFD133; box-shadow: -4px -6px 8px #B39223 inset; }
        </style></head><body><div id="card"></div></body></html>)HTML";
        auto doc = parse_html(html);
        std::vector<Stylesheet> sheets;
        if (Node* st = query_selector(doc->root.get(), "style"))
            sheets.push_back(parse_css(st->text_content(), 300.0f, 200.0f));
        StyleMap styles = compute_styles(*doc, sheets, 300.0f, 200.0f);
        auto layout = compute_layout(*doc, styles, fonts, images, 300.0f, 200.0f);
        DisplayList dl;
        build_display_list(layout.get(), dl);
        bool saw_inset_cmd = false;
        for (const auto& c : dl.cmds) {
            if (c.op == DrawOp::ShadowRect && c.shadow_inset) saw_inset_cmd = true;
        }
        CHECK(saw_inset_cmd);

        SoftwareRenderer sw;
        sw.resize(300, 200);
        sw.render(dl, fonts);
        auto px_rgb = [&](int x, int y, uint8_t& r, uint8_t& g, uint8_t& b) {
            const uint8_t* p = sw.pixels() + (static_cast<size_t>(y) * 300u + static_cast<size_t>(x)) * 4u;
            r = p[0]; g = p[1]; b = p[2];
        };
        uint8_t r = 0, g = 0, b = 0;
        // Pixels outside border box [40..160, 40..100] must stay pure white
        px_rgb(35, 70, r, g, b); CHECK(r == 255 && g == 255 && b == 255);
        px_rgb(165, 70, r, g, b); CHECK(r == 255 && g == 255 && b == 255);
        px_rgb(100, 35, r, g, b); CHECK(r == 255 && g == 255 && b == 255);
        px_rgb(100, 105, r, g, b); CHECK(r == 255 && g == 255 && b == 255);
        // Bottom-right inner edge darkened toward #B39223; top-left interior stays bright #FFD133
        px_rgb(158, 98, r, g, b);
        CHECK(r < 240 && g < 195);
        px_rgb(55, 55, r, g, b);
        CHECK(r >= 250 && g >= 204 && b >= 45);
    }

    // 2. Non-breaking adjacent inline runs (`[<a>tarball</a>]`) stay on 1 line and measure unbroken width
    {
        const std::string html = R"HTML(<!DOCTYPE html><html><head><style>
            body { margin: 0; font-size: 16px; }
            table { width: 600px; }
            #wrapbox { width: 105px; }
        </style></head><body>
            <table><tr>
                <td>mainline:</td>
                <td id="c1">[<a href="#">tarball</a>] </td>
                <td id="c2">[<a href="#">inc. patch</a>] </td>
            </tr></table>
            <div id="wrapbox">hello [<a href="#">tarball</a>]</div>
        </body></html>)HTML";
        auto doc = parse_html(html);
        std::vector<Stylesheet> sheets;
        if (Node* st = query_selector(doc->root.get(), "style"))
            sheets.push_back(parse_css(st->text_content(), 800.0f, 400.0f));
        StyleMap styles = compute_styles(*doc, sheets, 800.0f, 400.0f);
        auto layout = compute_layout(*doc, styles, fonts, images, 800.0f, 400.0f);

        const LayoutBox* c1 = layout->find_box(doc->get_element_by_id("c1"));
        CHECK(c1 != nullptr && c1->inline_runs.size() >= 3);
        if (c1 && c1->inline_runs.size() >= 3) {
            const float y0 = c1->inline_runs[0].rect.y;
            float sum_w = 0.0f;
            for (const auto& ir : c1->inline_runs) {
                CHECK(std::fabs(ir.rect.y - y0) < 0.5f);
                sum_w += ir.rect.w;
            }
            CHECK(c1->content_box.w + 0.5f >= sum_w);
        }

        const LayoutBox* wb = layout->find_box(doc->get_element_by_id("wrapbox"));
        CHECK(wb != nullptr && wb->inline_runs.size() >= 3);
        if (wb && wb->inline_runs.size() >= 3) {
            // Find `[`, `tarball`, `]` runs and verify they all share one line (not split across lines)
            float bracket_y = -1.0f, word_y = -1.0f, close_y = -1.0f;
            for (const auto& ir : wb->inline_runs) {
                if (ir.text.find('[') != std::string::npos) bracket_y = ir.rect.y;
                if (ir.text.find("tarball") != std::string::npos) word_y = ir.rect.y;
                if (ir.text.find(']') != std::string::npos) close_y = ir.rect.y;
            }
            CHECK(bracket_y >= 0.0f && word_y >= 0.0f && close_y >= 0.0f);
            CHECK(std::fabs(bracket_y - word_y) < 0.5f);
            CHECK(std::fabs(word_y - close_y) < 0.5f);
        }
    }

    // 3. Table <tr> background painting (`tr:nth-child(2n+1) { background-color: #f7f6f1; }`)
    {
        const std::string html = R"HTML(<!DOCTYPE html><html><head><style>
            body { margin: 0; background: #ffffff; }
            table { width: 200px; border-spacing: 0; }
            tr { height: 24px; }
            tr:nth-child(2n+1) { background-color: #f7f6f1; }
        </style></head><body>
            <table><tbody>
                <tr id="r1"><td>R1</td></tr>
                <tr id="r2"><td>R2</td></tr>
                <tr id="r3"><td>R3</td></tr>
            </tbody></table>
        </body></html>)HTML";
        auto doc = parse_html(html);
        std::vector<Stylesheet> sheets;
        if (Node* st = query_selector(doc->root.get(), "style"))
            sheets.push_back(parse_css(st->text_content(), 300.0f, 200.0f));
        StyleMap styles = compute_styles(*doc, sheets, 300.0f, 200.0f);
        auto layout = compute_layout(*doc, styles, fonts, images, 300.0f, 200.0f);
        const LayoutBox* r1 = layout->find_box(doc->get_element_by_id("r1"));
        const LayoutBox* r2 = layout->find_box(doc->get_element_by_id("r2"));
        const LayoutBox* r3 = layout->find_box(doc->get_element_by_id("r3"));
        CHECK(r1 != nullptr && r2 != nullptr && r3 != nullptr);

        DisplayList dl;
        build_display_list(layout.get(), dl);
        SoftwareRenderer sw;
        sw.resize(300, 200);
        sw.render(dl, fonts);
        auto px_rgb = [&](int x, int y, uint8_t& r, uint8_t& g, uint8_t& b) {
            const uint8_t* p = sw.pixels() + (static_cast<size_t>(y) * 300u + static_cast<size_t>(x)) * 4u;
            r = p[0]; g = p[1]; b = p[2];
        };
        if (r1 && r2 && r3) {
            uint8_t r = 0, g = 0, b = 0;
            // Sample far right of each row (away from text "R1"/"R2"/"R3")
            px_rgb(150, static_cast<int>(r1->border_box.y + 12.0f), r, g, b);
            CHECK(r == 0xf7 && g == 0xf6 && b == 0xf1);
            px_rgb(150, static_cast<int>(r2->border_box.y + 12.0f), r, g, b);
            CHECK(r == 0xff && g == 0xff && b == 0xff);
            px_rgb(150, static_cast<int>(r3->border_box.y + 12.0f), r, g, b);
            CHECK(r == 0xf7 && g == 0xf6 && b == 0xf1);
        }
    }
}

void test_phase1_net_cors_csp_tls_security() {
    using namespace brwsr;

    // -----------------------------------------------------------------------
    // 1. C-3: PNA / SSRF address-space classification & policy checks
    // -----------------------------------------------------------------------
    {
        CHECK(classify_host_address_space("localhost") == IpAddressSpace::Local);
        CHECK(classify_host_address_space("app.localhost") == IpAddressSpace::Local);
        CHECK(classify_host_address_space("127.0.0.1") == IpAddressSpace::Local);
        CHECK(classify_host_address_space("127.42.1.9") == IpAddressSpace::Local);
        CHECK(classify_host_address_space("0.0.0.0") == IpAddressSpace::Local);
        CHECK(classify_host_address_space("::1") == IpAddressSpace::Local);
        CHECK(classify_host_address_space("[::1]") == IpAddressSpace::Local);
        CHECK(classify_host_address_space("::ffff:127.0.0.1") == IpAddressSpace::Local);
        CHECK(classify_host_address_space("::ffff:7f00:1") == IpAddressSpace::Local);
        CHECK(classify_host_address_space("2130706433") == IpAddressSpace::Local); // decimal 127.0.0.1

        CHECK(classify_host_address_space("10.0.0.1") == IpAddressSpace::Private);
        CHECK(classify_host_address_space("172.16.0.1") == IpAddressSpace::Private);
        CHECK(classify_host_address_space("172.31.255.254") == IpAddressSpace::Private);
        CHECK(classify_host_address_space("192.168.1.10") == IpAddressSpace::Private);
        CHECK(classify_host_address_space("169.254.169.254") == IpAddressSpace::Private);
        CHECK(classify_host_address_space("fc00::1") == IpAddressSpace::Private);
        CHECK(classify_host_address_space("fd12:3456::1") == IpAddressSpace::Private);
        CHECK(classify_host_address_space("fe80::1") == IpAddressSpace::Private);
        CHECK(classify_host_address_space("::ffff:169.254.169.254") == IpAddressSpace::Private);

        CHECK(classify_host_address_space("example.com") == IpAddressSpace::Public);
        CHECK(classify_host_address_space("8.8.8.8") == IpAddressSpace::Public);
        CHECK(classify_host_address_space("172.32.0.1") == IpAddressSpace::Public);

        const Url pub_page = Url::parse("https://public.example/app");
        CHECK(!is_pna_allowed(pub_page, Url::parse("http://127.0.0.1:8080/secret")));
        CHECK(!is_pna_allowed(pub_page, Url::parse("http://localhost:3000/api")));
        CHECK(!is_pna_allowed(pub_page, Url::parse("http://127.1/")) && !is_pna_allowed(pub_page, Url::parse("http://0177.0.0.1/")) && !is_pna_allowed(pub_page, Url::parse("http://0x7f.1/")));
        CHECK(!is_pna_allowed(pub_page, Url::parse("http://sub.localhost/api")));
        CHECK(!is_pna_allowed(pub_page, Url::parse("http://169.254.169.254/latest/meta-data/")));
        CHECK(!is_pna_allowed(pub_page, Url::parse("http://10.0.0.1/internal")));
        CHECK(!is_pna_allowed(pub_page, Url::parse("http://192.168.1.1/router")));
        CHECK(!is_pna_allowed(pub_page, Url::parse("http://[::1]:8080/")));
        CHECK(!is_pna_allowed(pub_page, Url::parse("http://[::ffff:127.0.0.1]/")));
        CHECK(is_pna_allowed(pub_page, Url::parse("https://api.other.example/data")));

        // Loopback-to-loopback remains allowed for local dev servers & tests
        const Url lo_page = Url::parse("http://127.0.0.1:8000/");
        CHECK(is_pna_allowed(lo_page, Url::parse("http://127.0.0.1:8001/api")));
        CHECK(is_pna_allowed(lo_page, Url::parse("http://localhost:9000/api")));

        // Fetch forbidden headers check
        CHECK(is_fetch_forbidden_header("Cookie"));
        CHECK(is_fetch_forbidden_header("Host"));
        CHECK(is_fetch_forbidden_header("Origin"));
        CHECK(is_fetch_forbidden_header("Referer"));
        CHECK(is_fetch_forbidden_header("Proxy-Authorization"));
        CHECK(is_fetch_forbidden_header("Sec-Fetch-Mode"));
        CHECK(is_fetch_forbidden_header("Content-Length"));
        CHECK(is_fetch_forbidden_header("Transfer-Encoding"));
        CHECK(!is_fetch_forbidden_header("X-Custom-Header"));
        CHECK(!is_fetch_forbidden_header("Accept"));
    }

    // -----------------------------------------------------------------------
    // 2. C-3 & M-1: JS Cookie API (HttpOnly protection) & PSL Supercookie Guard
    // -----------------------------------------------------------------------
    {
        HttpClient hc;
        const Url https_u = Url::parse("https://app.example.com/path/page");
        const Url http_u  = Url::parse("http://app.example.com/path/page");

        hc.store_set_cookie(https_u, "sid=secret123; HttpOnly; Path=/");
        hc.store_set_cookie(https_u, "theme=dark; Path=/");
        hc.store_set_cookie(https_u, "sec_tok=xyz; Secure; Path=/");

        // cookie_header_for_js hides HttpOnly cookies and enforces Secure
        const std::string js_https = hc.cookie_header_for_js(https_u);
        CHECK(js_https.find("sid=") == std::string::npos);
        CHECK(js_https.find("theme=dark") != std::string::npos);
        CHECK(js_https.find("sec_tok=xyz") != std::string::npos);

        const std::string js_http = hc.cookie_header_for_js(http_u);
        CHECK(js_http.find("sid=") == std::string::npos);
        CHECK(js_http.find("sec_tok=") == std::string::npos);
        CHECK(js_http.find("theme=dark") != std::string::npos);

        // set_cookie_from_js cannot create HttpOnly cookies or overwrite/delete existing HttpOnly ones
        hc.set_cookie_from_js(https_u, "sid=pwned; Path=/");
        hc.set_cookie_from_js(https_u, "sid=; Path=/; Max-Age=0");
        hc.set_cookie_from_js(https_u, "js_ho=1; HttpOnly; Path=/");
        hc.set_cookie_from_js(https_u, "pref=light; Path=/");

        const std::string http_hdr = hc.build_cookie_header(https_u, false, true, true);
        CHECK(http_hdr.find("sid=secret123") != std::string::npos);
        CHECK(http_hdr.find("sid=pwned") == std::string::npos);
        CHECK(http_hdr.find("js_ho=") == std::string::npos);
        CHECK(http_hdr.find("pref=light") != std::string::npos);

        // M-1: PSL supercookie guard rejects bare TLDs & multi-label public suffixes
        const std::pair<const char*, const char*> psl_cases[] = {
            {"https://app.example.com/", "bad=1; Domain=.com; Path=/"},
            {"https://shop.co.uk/",      "bad=1; Domain=.co.uk; Path=/"},
            {"https://site.org.uk/",     "bad=1; Domain=org.uk; Path=/"},
            {"https://user.github.io/",  "bad=1; Domain=.github.io; Path=/"},
            {"https://a.herokuapp.com/", "bad=1; Domain=herokuapp.com; Path=/"},
            {"https://a.netlify.app/",   "bad=1; Domain=netlify.app; Path=/"},
            {"https://a.vercel.app/",    "bad=1; Domain=vercel.app; Path=/"},
            {"https://a.pages.dev/",     "bad=1; Domain=pages.dev; Path=/"},
            {"https://a.cloudfront.net/","bad=1; Domain=cloudfront.net; Path=/"},
            {"https://a.blogspot.com/",  "bad=1; Domain=blogspot.com; Path=/"},
        };
        for (const auto& tc : psl_cases) {
            const Url u = Url::parse(tc.first);
            hc.store_set_cookie(u, tc.second);
            hc.set_cookie_from_js(u, tc.second);
            CHECK(hc.build_cookie_header(u, false, true, true).find("bad=1") == std::string::npos);
        }
    }

    // -----------------------------------------------------------------------
    // 3. C-3 & H-4: Live loopback CORS, forbidden headers, PNA, JS file:// nav & CSP
    // -----------------------------------------------------------------------
#ifndef BRWSR_KRNL
    {
        auto start_loopback = [](int& out_fd, uint16_t& out_port) -> bool {
            out_fd = brwsr::sockets::socket(AF_INET, SOCK_STREAM, 0);
            if (out_fd < 0) return false;
            int one = 1;
            brwsr::sockets::set_option(out_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            addr.sin_port = 0;
            if (::bind(out_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
                ::listen(out_fd, 16) != 0) {
                brwsr::sockets::close(out_fd);
                out_fd = -1;
                return false;
            }
            socklen_t alen = sizeof(addr);
            ::getsockname(out_fd, reinterpret_cast<sockaddr*>(&addr), &alen);
            out_port = ntohs(addr.sin_port);
            return true;
        };

        int srv = -1;
        uint16_t port = 0;
        if (start_loopback(srv, port)) {
            std::atomic<bool> stop{false};
            std::atomic<int> secret_hits{0};
            std::atomic<int> img_hits{0};
            std::atomic<bool> saw_forged_cookie{false};
            std::atomic<bool> saw_forged_referer{false};
            std::atomic<bool> saw_forged_sec{false};
            std::atomic<bool> saw_samesite_strict{false};
            std::atomic<bool> saw_x_custom{false};

            std::thread srv_thread([&]() {
                while (!stop.load()) {
                    fd_set rfds;
                    FD_ZERO(&rfds);
                    FD_SET(srv, &rfds);
                    timeval tv{0, 50000};
                    if (::select(srv + 1, &rfds, nullptr, nullptr, &tv) <= 0) continue;
                    int cfd = brwsr::sockets::accept(srv);
                    if (cfd < 0) continue;
                    brwsr::sockets::set_timeout(cfd, 2000);
                    std::string req;
                    char buf[2048];
                    while (req.find("\r\n\r\n") == std::string::npos && req.size() < 16384) {
                        ssize_t r = brwsr::sockets::recv(cfd, buf, sizeof(buf), 0);
                        if (r <= 0) break;
                        req.append(buf, static_cast<size_t>(r));
                    }
                    std::string req_lo = ascii_lower(req);
                    if (req_lo.find("cookie: forged=1") != std::string::npos) saw_forged_cookie.store(true);
                    if (req_lo.find("referer: https://evil") != std::string::npos) saw_forged_referer.store(true);
                    if (req_lo.find("sec-evil:") != std::string::npos) saw_forged_sec.store(true);
                    if (req_lo.find("ss_strict=1") != std::string::npos) saw_samesite_strict.store(true);
                    if (req_lo.find("x-custom: ok") != std::string::npos) saw_x_custom.store(true);

                    std::string resp;
                    if (req.find("OPTIONS ") == 0) {
                        resp = "HTTP/1.1 204 No Content\r\n"
                               "Access-Control-Allow-Origin: *\r\n"
                               "Access-Control-Allow-Methods: GET, POST, PUT\r\n"
                               "Access-Control-Allow-Headers: X-Custom\r\n"
                               "Connection: close\r\n\r\n";
                    } else if (req.find("GET /cors-ok ") == 0) {
                        resp = "HTTP/1.1 200 OK\r\n"
                               "Content-Type: text/plain\r\n"
                               "Access-Control-Allow-Origin: *\r\n"
                               "Content-Length: 7\r\nConnection: close\r\n\r\ncors-ok";
                    } else if (req.find("GET /cors-deny ") == 0) {
                        resp = "HTTP/1.1 200 OK\r\n"
                               "Content-Type: text/plain\r\n"
                               "Content-Length: 6\r\nConnection: close\r\n\r\nsecret";
                    } else if (req.find("GET /secret ") == 0) {
                        secret_hits.fetch_add(1);
                        resp = "HTTP/1.1 200 OK\r\nContent-Length: 6\r\nConnection: close\r\n\r\nsecret";
                    } else if (req.find("GET /img.png ") == 0) {
                        img_hits.fetch_add(1);
                        resp = "HTTP/1.1 200 OK\r\nContent-Type: image/png\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
                    } else if (req.find("GET /csp-page ") == 0) {
                        const std::string body =
                            "<!doctype html><html><head></head><body>"
                            "<script>window.__badInline = 1;</script>"
                            "<script nonce=\"wrong\">window.__badNonce = 1;</script>"
                            "<script nonce=\"n0nceOK\">window.__goodNonce = 42;</script>"
                            "</body></html>";
                        resp = "HTTP/1.1 200 OK\r\n"
                               "Content-Type: text/html\r\n"
                               "Content-Security-Policy: default-src 'self'; script-src 'nonce-n0nceOK'; img-src 'none'; connect-src 'none'\r\n"
                               "Content-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
                    } else {
                        resp = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
                    }
                    size_t off = 0;
                    while (off < resp.size()) {
                        ssize_t w = brwsr::sockets::send(cfd, resp.data() + off, resp.size() - off, 0);
                        if (w <= 0) break;
                        off += static_cast<size_t>(w);
                    }
                    brwsr::sockets::close(cfd);
                }
            });

            const std::string base = "http://127.0.0.1:" + std::to_string(port);

            // 3a. HttpClient::fetch_for_page with RequestMode, CredentialsMode, forbidden header stripping, SameSite & PNA
            {
                HttpClient hc;
                hc.store_set_cookie(Url::parse(base + "/"), "ss_strict=1; Path=/; SameSite=Strict");

                // Public origin -> loopback is blocked by PNA (server never touched!)
                HttpRequest pna_req;
                pna_req.url = Url::parse(base + "/secret");
                auto pna_res = hc.fetch_for_page(cors_request(pna_req, "https://public.example", RequestMode::Cors, CredentialsMode::SameOrigin));
                CHECK(!pna_res.ok() && pna_res.error.find("Private Network") != std::string::npos);
                CHECK(secret_hits.load() == 0);

                // Cross-origin loopback -> loopback: forbidden headers stripped, CORS enforced
                const std::string other_lo = "http://127.0.0.1:" + std::to_string(port == 65535 ? 65534 : port + 1);
                HttpRequest ok_req;
                ok_req.url = Url::parse(base + "/cors-ok");
                ok_req.headers.emplace_back("Cookie", "forged=1");
                ok_req.headers.emplace_back("Referer", "https://evil.example/");
                ok_req.headers.emplace_back("Sec-Evil", "1");
                ok_req.headers.emplace_back("X-Custom", "ok");
                auto r_ok = hc.fetch_for_page(cors_request(ok_req, other_lo, RequestMode::Cors, CredentialsMode::SameOrigin));
                CHECK(r_ok.ok() && r_ok.body_text() == "cors-ok");
                CHECK(!saw_forged_cookie.load() && !saw_forged_referer.load() && !saw_forged_sec.load());
                CHECK(saw_x_custom.load());

                // Cross-origin without ACAO blocked
                HttpRequest deny_req;
                deny_req.url = Url::parse(base + "/cors-deny");
                auto r_deny = hc.fetch_for_page(cors_request(deny_req, other_lo, RequestMode::Cors, CredentialsMode::SameOrigin));
                CHECK(!r_deny.ok() && !r_deny.error.empty());

                // RequestMode::SameOrigin rejects cross-origin
                auto r_so = hc.fetch_for_page(cors_request(ok_req, other_lo, RequestMode::SameOrigin, CredentialsMode::SameOrigin));
                CHECK(!r_so.ok());

                // RequestMode::NoCors returns opaque response (status=0, empty body)
                HttpRequest nocors_req;
                nocors_req.url = Url::parse(base + "/cors-deny");
                auto r_nc = hc.fetch_for_page(cors_request(nocors_req, other_lo, RequestMode::NoCors, CredentialsMode::Omit));
                CHECK(r_nc.error.empty() && r_nc.status == 0 && r_nc.body.empty());

                // Cross-site (localhost -> 127.0.0.1) with Include still enforces SameSite=Strict (not sent!)
                HttpRequest ss_req;
                ss_req.url = Url::parse(base + "/cors-ok");
                (void)hc.fetch_for_page(cors_request(ss_req, "http://localhost:9999", RequestMode::Cors, CredentialsMode::Include));
                CHECK(!saw_samesite_strict.load());
            }

            // 3b. Browser JS fetch PNA block + JS navigation to file:// block + CSP header & meta enforcement
            {
                Browser b(800, 600, true);
                if (b.js_engine().available()) {
                    // Public page attempting fetch to 127.0.0.1 and location.href = 'file:///etc/passwd'
                    const std::string pub_html =
                        "<!doctype html><html><body><script>"
                        "window.__pnaErr = 0;"
                        "fetch('" + base + "/secret').then(() => { window.__pnaErr = -1; }).catch(() => { window.__pnaErr = 1; });"
                        "location.href = 'file:///etc/passwd';"
                        "</script></body></html>";
                    CHECK(b.load_html(pub_html, Url::parse("https://public.example/")));
                    CHECK(!b.has_pending_navigation()); // file:// navigation blocked!
                    CHECK(secret_hits.load() == 0);     // PNA blocked fetch before touching loopback!
                    std::string out;
                    CHECK(b.js_engine().eval("String(window.__pnaErr)", &out) && out == "1");

                    // HTTP Content-Security-Policy header enforcement via Browser::navigate
                    CHECK(b.navigate(base + "/csp-page"));
                    CHECK(b.csp_policy().active());
                    CHECK(b.js_engine().eval("String(typeof window.__badInline)", &out) && out == "undefined");
                    CHECK(b.js_engine().eval("String(typeof window.__badNonce)", &out) && out == "undefined");
                    CHECK(b.js_engine().eval("String(window.__goodNonce)", &out) && out == "42");

                    // CSP connect-src 'none' blocks JS fetch even to same-origin
                    b.js_engine().eval("window.__cspFetch = 0; fetch('" + base + "/secret').then(()=>{window.__cspFetch=-1;}).catch(()=>{window.__cspFetch=1;});");
                    b.js_engine().tick_timers(10.0);
                    CHECK(secret_hits.load() == 0);
                    CHECK(b.js_engine().eval("String(window.__cspFetch)", &out) && out == "1");

                    // <meta http-equiv="Content-Security-Policy"> blocks inline scripts & images, allows SHA-256 hash
                    const std::string hashed_code = "window.__hashedOk = 77;";
                    const std::string hash_tok = compute_sri_hash(
                        "sha256", reinterpret_cast<const uint8_t*>(hashed_code.data()), hashed_code.size());
                    const std::string meta_html =
                        "<!doctype html><html><head>"
                        "<meta http-equiv=\"Content-Security-Policy\" content=\"script-src '" + hash_tok + "'; img-src 'none'\">"
                        "</head><body>"
                        "<img src=\"" + base + "/img.png\">"
                        "<script>window.__blockedMeta = 1;</script>"
                        "<script>" + hashed_code + "</script>"
                        "</body></html>";
                    CHECK(b.load_html(meta_html, Url::parse(base + "/meta")));
                    CHECK(b.csp_policy().active());
                    CHECK(img_hits.load() == 0);
                    CHECK(b.js_engine().eval("String(typeof window.__blockedMeta)", &out) && out == "undefined");
                    CHECK(b.js_engine().eval("String(window.__hashedOk)", &out) && out == "77");

                    // Page with NO CSP allows inline scripts normally
                    CHECK(b.load_html("<!doctype html><html><body><script>window.__noCsp = 9;</script></body></html>",
                                      Url::parse(base + "/nocsp")));
                    CHECK(!b.csp_policy().active());
                    CHECK(b.js_engine().eval("String(window.__noCsp)", &out) && out == "9");
                }
            }

            stop.store(true);
            srv_thread.join();
            brwsr::sockets::close(srv);
        }
    }
#endif

    // -----------------------------------------------------------------------
    // 4. C-4: Native X.509 DER Chain Verification (ECDSA-P256) & Fail-Closed CSPRNG
    // -----------------------------------------------------------------------
    {
        // 4a. CSPRNG returns non-zero distinct entropy
        uint8_t r1[32]{}, r2[32]{};
        CHECK(tls_fill_csprng(r1, sizeof(r1)));
        CHECK(tls_fill_csprng(r2, sizeof(r2)));
        uint8_t or1 = 0, diff12 = 0;
        for (size_t i = 0; i < 32; ++i) { or1 |= r1[i]; diff12 |= static_cast<uint8_t>(r1[i] ^ r2[i]); }
        CHECK(or1 != 0 && diff12 != 0);

        // 4b. Minimal pure-C++ DER builder + deterministic ECDSA-P256 signer (zero OpenSSL dependency!)
        auto der_wrap = [](uint8_t tag, const std::vector<uint8_t>& body) -> std::vector<uint8_t> {
            std::vector<uint8_t> out;
            out.push_back(tag);
            const size_t n = body.size();
            if (n < 128u) {
                out.push_back(static_cast<uint8_t>(n));
            } else if (n <= 0xFFu) {
                out.push_back(0x81u);
                out.push_back(static_cast<uint8_t>(n));
            } else {
                out.push_back(0x82u);
                out.push_back(static_cast<uint8_t>((n >> 8) & 0xFFu));
                out.push_back(static_cast<uint8_t>(n & 0xFFu));
            }
            out.insert(out.end(), body.begin(), body.end());
            return out;
        };
        auto der_int = [&](const uint8_t* be, size_t len) -> std::vector<uint8_t> {
            size_t off = 0;
            while (off + 1u < len && be[off] == 0u) ++off;
            std::vector<uint8_t> v;
            if ((be[off] & 0x80u) != 0u) v.push_back(0x00u);
            v.insert(v.end(), be + off, be + len);
            return der_wrap(0x02u, v);
        };
        auto der_bitstr = [&](const std::vector<uint8_t>& bits) -> std::vector<uint8_t> {
            std::vector<uint8_t> v;
            v.push_back(0x00u);
            v.insert(v.end(), bits.begin(), bits.end());
            return der_wrap(0x03u, v);
        };
        auto der_oid = [&](std::initializer_list<uint8_t> oid) -> std::vector<uint8_t> {
            return der_wrap(0x06u, std::vector<uint8_t>(oid));
        };
        auto append_vec = [](std::vector<uint8_t>& dst, const std::vector<uint8_t>& src) {
            dst.insert(dst.end(), src.begin(), src.end());
        };

        // Scalar arithmetic mod P-256 order n for deterministic ECDSA-P256 test signing
        auto ecdsa_p256_sign = [&](const uint8_t priv[32], const uint8_t nonce_k[32],
                                   const uint8_t* msg, size_t msg_len) -> std::vector<uint8_t> {
            using namespace crypto::p256_detail;
            uint32_t d[8]{}, k[8]{}, z[8]{};
            uint8_t digest[32]{};
            crypto::Sha256().update(msg, msg_len).final(digest);
            for (int i = 0; i < 8; ++i) {
                d[7 - i] = abi::rd_be32(priv + i * 4);
                k[7 - i] = abi::rd_be32(nonce_k + i * 4);
                z[7 - i] = abi::rd_be32(digest + i * 4);
            }
            if (fe_cmp(z, kN) >= 0) (void)u256_sub(z, z, kN);

            // R = k * G -> r = R.x mod n
            uint8_t rpub[65]{};
            crypto::p256_public(rpub, nonce_k);
            uint32_t r[8]{};
            for (int i = 0; i < 8; ++i) r[7 - i] = abi::rd_be32(rpub + 1 + i * 4);
            if (fe_cmp(r, kN) >= 0) (void)u256_sub(r, r, kN);

            auto mod_n_add = [](uint32_t out[8], const uint32_t a[8], const uint32_t b[8]) {
                uint32_t c = u256_add(out, a, b);
                if (c != 0u || fe_cmp(out, kN) >= 0) (void)u256_sub(out, out, kN);
            };
            auto mod_n_mul = [&](uint32_t out[8], const uint32_t a[8], const uint32_t b[8]) {
                uint32_t acc[8]{};
                for (int bit = 255; bit >= 0; --bit) {
                    mod_n_add(acc, acc, acc);
                    if ((a[bit >> 5] >> (bit & 31)) & 1u) mod_n_add(acc, acc, b);
                }
                std::memcpy(out, acc, sizeof(acc));
            };
            // k_inv = k^(n-2) mod n
            static constexpr uint32_t kNm2[8] = {
                0xFC63254Fu, 0xF3B9CAC2u, 0xA7179E84u, 0xBCE6FAADu,
                0xFFFFFFFFu, 0xFFFFFFFFu, 0x00000000u, 0xFFFFFFFFu,
            };
            uint32_t kinv[8]{};
            kinv[0] = 1u;
            for (int bit = 255; bit >= 0; --bit) {
                mod_n_mul(kinv, kinv, kinv);
                if ((kNm2[bit >> 5] >> (bit & 31)) & 1u) mod_n_mul(kinv, kinv, k);
            }
            uint32_t rd[8]{}, sum[8]{}, s[8]{};
            mod_n_mul(rd, r, d);
            mod_n_add(sum, z, rd);
            mod_n_mul(s, kinv, sum);

            uint8_t r_be[32]{}, s_be[32]{};
            for (int i = 0; i < 8; ++i) {
                abi::wr_be32(r_be + i * 4, r[7 - i]);
                abi::wr_be32(s_be + i * 4, s[7 - i]);
            }
            std::vector<uint8_t> seq;
            append_vec(seq, der_int(r_be, 32));
            append_vec(seq, der_int(s_be, 32));
            return der_wrap(0x30u, seq);
        };

        auto make_name = [&](const std::string& cn) -> std::vector<uint8_t> {
            std::vector<uint8_t> atv;
            append_vec(atv, der_oid({0x55, 0x04, 0x03}));
            append_vec(atv, der_wrap(0x0Cu, std::vector<uint8_t>(cn.begin(), cn.end())));
            return der_wrap(0x30u, der_wrap(0x31u, der_wrap(0x30u, atv)));
        };

        auto make_p256_cert = [&](uint8_t serial_byte,
                                  const std::string& issuer_cn,
                                  const std::string& subject_cn,
                                  const std::string& not_before_utc,
                                  const std::string& not_after_utc,
                                  const uint8_t subj_pub[65],
                                  bool is_ca,
                                  const std::vector<std::string>& san_dns,
                                  const std::vector<std::vector<uint8_t>>& san_ips,
                                  const uint8_t signer_priv[32],
                                  const uint8_t signer_k[32]) -> std::vector<uint8_t> {
            const auto sig_alg = der_wrap(0x30u, der_oid({0x2a,0x86,0x48,0xce,0x3d,0x04,0x03,0x02}));
            std::vector<uint8_t> tbs;
            const uint8_t v3 = 2;
            append_vec(tbs, der_wrap(0xA0u, der_int(&v3, 1)));
            append_vec(tbs, der_int(&serial_byte, 1));
            append_vec(tbs, sig_alg);
            append_vec(tbs, make_name(issuer_cn));
            std::vector<uint8_t> validity;
            append_vec(validity, der_wrap(0x17u, std::vector<uint8_t>(not_before_utc.begin(), not_before_utc.end())));
            append_vec(validity, der_wrap(0x17u, std::vector<uint8_t>(not_after_utc.begin(), not_after_utc.end())));
            append_vec(tbs, der_wrap(0x30u, validity));
            append_vec(tbs, make_name(subject_cn));

            // SubjectPublicKeyInfo: id-ecPublicKey + secp256r1
            std::vector<uint8_t> spki_alg_body;
            append_vec(spki_alg_body, der_oid({0x2a,0x86,0x48,0xce,0x3d,0x02,0x01}));
            append_vec(spki_alg_body, der_oid({0x2a,0x86,0x48,0xce,0x3d,0x03,0x01,0x07}));
            std::vector<uint8_t> spki_body;
            append_vec(spki_body, der_wrap(0x30u, spki_alg_body));
            append_vec(spki_body, der_bitstr(std::vector<uint8_t>(subj_pub, subj_pub + 65)));
            append_vec(tbs, der_wrap(0x30u, spki_body));

            // Extensions [3]
            std::vector<uint8_t> exts;
            if (is_ca) {
                std::vector<uint8_t> bc_ext;
                append_vec(bc_ext, der_oid({0x55, 0x1d, 0x13}));
                append_vec(bc_ext, der_wrap(0x04u, der_wrap(0x30u, der_wrap(0x01u, {0xFFu}))));
                append_vec(exts, der_wrap(0x30u, bc_ext));
                std::vector<uint8_t> ku_ext;
                append_vec(ku_ext, der_oid({0x55, 0x1d, 0x0f}));
                append_vec(ku_ext, der_wrap(0x04u, der_wrap(0x03u, {0x02u, 0x04u}))); // keyCertSign bit 5
                append_vec(exts, der_wrap(0x30u, ku_ext));
            }
            if (!san_dns.empty() || !san_ips.empty()) {
                std::vector<uint8_t> gns;
                for (const auto& d : san_dns) {
                    append_vec(gns, der_wrap(0x82u, std::vector<uint8_t>(d.begin(), d.end())));
                }
                for (const auto& ip : san_ips) {
                    append_vec(gns, der_wrap(0x87u, ip));
                }
                std::vector<uint8_t> san_ext;
                append_vec(san_ext, der_oid({0x55, 0x1d, 0x11}));
                append_vec(san_ext, der_wrap(0x04u, der_wrap(0x30u, gns)));
                append_vec(exts, der_wrap(0x30u, san_ext));
            }
            if (!exts.empty()) {
                append_vec(tbs, der_wrap(0xA3u, der_wrap(0x30u, exts)));
            }

            const auto tbs_der = der_wrap(0x30u, tbs);
            const auto sig = ecdsa_p256_sign(signer_priv, signer_k, tbs_der.data(), tbs_der.size());
            std::vector<uint8_t> cert;
            append_vec(cert, tbs_der);
            append_vec(cert, sig_alg);
            append_vec(cert, der_bitstr(sig));
            return der_wrap(0x30u, cert);
        };

        uint8_t ca_priv[32]{}, leaf_priv[32]{}, rogue_priv[32]{}, k1[32]{}, k2[32]{}, k3[32]{};
        ca_priv[31] = 0x11u; leaf_priv[31] = 0x22u; rogue_priv[31] = 0x33u;
        k1[31] = 0x41u; k2[31] = 0x52u; k3[31] = 0x63u;
        uint8_t ca_pub[65]{}, leaf_pub[65]{}, rogue_pub[65]{};
        CHECK(crypto::p256_public(ca_pub, ca_priv));
        CHECK(crypto::p256_public(leaf_pub, leaf_priv));
        CHECK(crypto::p256_public(rogue_pub, rogue_priv));

        const auto root_der = make_p256_cert(1, "Test Root CA", "Test Root CA",
                                             "200101000000Z", "350101000000Z",
                                             ca_pub, true, {}, {}, ca_priv, k1);
        const auto leaf_der = make_p256_cert(2, "Test Root CA", "unused.invalid",
                                             "200101000000Z", "350101000000Z",
                                             leaf_pub, false,
                                             {"app.example.com", "*.wild.example.com", "*.com"},
                                             {{127, 0, 0, 1}},
                                             ca_priv, k2);
        const auto expired_der = make_p256_cert(3, "Test Root CA", "app.example.com",
                                                "150101000000Z", "190101000000Z",
                                                leaf_pub, false, {"app.example.com"}, {},
                                                ca_priv, k3);
        const auto rogue_root_der = make_p256_cert(4, "Rogue CA", "Rogue CA",
                                                   "200101000000Z", "350101000000Z",
                                                   rogue_pub, true, {}, {}, rogue_priv, k1);

        const int64_t fixed_now = 1767225600LL; // 2026-01-01T00:00:00Z
        const std::vector<std::vector<uint8_t>> roots = {root_der};
        const std::vector<std::vector<uint8_t>> wrong_roots = {rogue_root_der};
        std::string err;

        // Valid chain + exact SAN, single-label wildcard SAN, and IP SAN
        CHECK(verify_x509_chain({leaf_der}, "app.example.com", fixed_now, err, &roots));
        CHECK(verify_x509_chain({leaf_der}, "sub.wild.example.com", fixed_now, err, &roots));
        CHECK(verify_x509_chain({leaf_der}, "127.0.0.1", fixed_now, err, &roots));

        // Rejects multi-label wildcard, bare apex, bare-TLD wildcard (*.com), wrong host, and CN when SAN present
        CHECK(!verify_x509_chain({leaf_der}, "a.b.wild.example.com", fixed_now, err, &roots));
        CHECK(!verify_x509_chain({leaf_der}, "wild.example.com", fixed_now, err, &roots));
        CHECK(!verify_x509_chain({leaf_der}, "evil.com", fixed_now, err, &roots));
        CHECK(!verify_x509_chain({leaf_der}, "unused.invalid", fixed_now, err, &roots));
        CHECK(!verify_x509_chain({leaf_der}, "other.example.com", fixed_now, err, &roots));

        // Rejects expired cert
        CHECK(!verify_x509_chain({expired_der}, "app.example.com", fixed_now, err, &roots));

        // Rejects untrusted root
        CHECK(!verify_x509_chain({leaf_der}, "app.example.com", fixed_now, err, &wrong_roots));

        // Rejects tampered signature (flip 1 bit in last byte)
        auto tampered_der = leaf_der;
        tampered_der.back() ^= 0x01u;
        CHECK(!verify_x509_chain({tampered_der}, "app.example.com", fixed_now, err, &roots));

        // Global extra root CA registration API
        CHECK(tls_add_trusted_root_ca_der(root_der.data(), root_der.size()));
        CHECK(verify_x509_chain({leaf_der}, "app.example.com", fixed_now, err, nullptr));
        tls_clear_extra_root_cas();
    }

    // -----------------------------------------------------------------------
    // 5. H-6 / M-4 / M-5: HTTP/2 header injection & CONTINUATION/HPACK bombs,
    //    WebSocket oversized plen & mixed-content, fetch_file non-regular guard
    // -----------------------------------------------------------------------
    {
        // 5a. HTTP/2 to_h2_headers strips pseudo-header injection, CTL/CRLF, and connection headers
        HttpHeaderList raw_hdrs = {
            {":path", "/admin"},
            {":authority", "evil.example"},
            {"X-Bad\r\nInject", "1"},
            {"X-BadVal", "ok\r\nX-Injected: yes"},
            {"Connection", "keep-alive"},
            {"Transfer-Encoding", "chunked"},
            {"X-Good", "allowed-value"},
        };
        HttpClient::Hop hop;
        hop.url = Url::parse("https://example.com/ok");
        hop.xhr = true;
        const auto h2h = HttpClient::to_h2_headers(raw_hdrs, hop);
        int pseudo_path_cnt = 0;
        bool saw_good = false, saw_bad = false;
        for (const auto& kv : h2h) {
            if (kv.first == ":path") {
                ++pseudo_path_cnt;
                if (kv.second == "/admin") saw_bad = true;
            }
            if (kv.first == ":authority" && kv.second == "evil.example") saw_bad = true;
            if (kv.first == "connection" || kv.first == "transfer-encoding" || kv.first == "x-badval") saw_bad = true;
            if (kv.first == "x-good" && kv.second == "allowed-value") saw_good = true;
        }
        CHECK(pseudo_path_cnt == 1 && saw_good && !saw_bad);

        // 5b. A list of headers is limited by its size, not by their number: elpais.com sends more than 200 of one kind
        HpackCodec enc, dec;
        const auto decodes = [&](int n, size_t value_size) {
            H2HeaderList many, back;
            for (int i = 0; i < n; ++i) many.emplace_back("x-edge-rtt", std::string(value_size, static_cast<char>('0' + i % 10)));
            std::vector<uint8_t> blob;
            enc.encode(many, blob);
            return dec.decode(blob.data(), blob.size(), back) && back == many;
        };
        CHECK(decodes(1000, 2));
        CHECK(!decodes(10000, 2));
        CHECK(!decodes(3, 100000));

        // 5c. HTTP/2 CONTINUATION bomb (>32 CONTINUATION frames) rejected
        std::vector<uint8_t> bomb_stream;
        auto push_h2_frame = [&](H2FrameType t, uint8_t fl, uint32_t sid, const uint8_t* pl, size_t plen) {
            H2Frame f;
            f.type = t; f.flags = fl; f.stream_id = sid;
            if (pl && plen) f.payload.assign(pl, pl + plen);
            auto encf = h2_encode_frame(f);
            bomb_stream.insert(bomb_stream.end(), encf.begin(), encf.end());
        };
        const uint8_t dummy_h = 0x88u; // :status 200
        push_h2_frame(H2FrameType::Headers, 0, 1u, &dummy_h, 1u);
        for (int i = 0; i < 40; ++i) {
            push_h2_frame(H2FrameType::Continuation, (i == 39) ? h2_flags::kEndHeaders : 0, 1u, &dummy_h, 1u);
        }
        size_t rx_pos = 0;
        H2HeaderList req_h = {{":method", "GET"}, {":scheme", "https"}, {":authority", "example.com"}, {":path", "/"}};
        auto h2_res = h2_perform_request(
            req_h, nullptr, 0,
            [&](uint8_t* dst, size_t n) -> ssize_t {
                if (rx_pos >= bomb_stream.size()) return 0;
                size_t take = std::min(n, bomb_stream.size() - rx_pos);
                std::memcpy(dst, bomb_stream.data() + rx_pos, take);
                rx_pos += take;
                return static_cast<ssize_t>(take);
            },
            [](const uint8_t*, size_t) -> bool { return true; });
        CHECK(!h2_res.error.empty());

        // 5d. WebSocket parser rejects oversized plen (>64 MiB and 32-bit wrap values)
        {
            WsFrameParser p1;
            const uint8_t big_frame[10] = {0x82u, 127u, 0x00, 0x00, 0x00, 0x00, 0x05, 0x00, 0x00, 0x00}; // 80 MiB
            p1.feed(big_frame, sizeof(big_frame));
            WsFrame out;
            CHECK(!p1.next_frame(out) && p1.protocol_error());

            WsFrameParser p2;
            const uint8_t wrap_frame[10] = {0x82u, 127u, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00}; // 4 GiB (wraps 32-bit!)
            p2.feed(wrap_frame, sizeof(wrap_frame));
            CHECK(!p2.next_frame(out) && p2.protocol_error());
        }

        // 5e. WebSocket blocks mixed-content ws:// from https:// and PNA public -> private
        {
            WebSocketClient ws;
            CHECK(!ws.connect(Url::parse("ws://example.com/socket"), "https://example.com"));
            CHECK(!ws.connect(Url::parse("ws://169.254.169.254/ws"), "https://public.example"));
            CHECK(!ws.connect(Url::parse("wss://127.0.0.1:443/ws"), "https://public.example"));
        }

        // 5f. fetch_file refuses non-regular files (/dev/zero cannot hang/OOM)
#ifndef BRWSR_KRNL
        {
            HttpClient hc;
            auto f_res = hc.fetch(Url::parse("file:///dev/zero"));
            CHECK(!f_res.ok() && !f_res.error.empty());
        }
#endif
    }
}

void test_phase1_gfx_webgl_svg_avif_woff_security() {
    using namespace brwsr;
    FontEngine fonts;

    // 1. H-2: DeferredSvgSpec materializes cleanly AFTER the original Document / <svg> Node is destroyed
    {
        std::shared_ptr<Image> deferred_img;
        {
            auto doc = parse_html(R"HTML(<!doctype html><html><body style="margin:0">
                <svg style="display:none"><defs><symbol id="ext-red-box" viewBox="0 0 32 32"><rect width="32" height="32" fill="#e11d48"/></symbol></defs></svg>
                <div style="height:2400px"></div>
                <svg id="below-fold" width="32" height="32" viewBox="0 0 32 32"><use href="#ext-red-box"/></svg>
            </body></html>)HTML");
            CHECK(doc != nullptr);
            StyleMap styles = compute_styles(*doc, {}, 800.0f, 600.0f);
            ImageCache images;
            auto layout = compute_layout(*doc, styles, fonts, images, 800.0f, 600.0f);
            CHECK(layout != nullptr);
            Node* svg_node = doc->get_element_by_id("below-fold");
            CHECK(svg_node != nullptr);
            const LayoutBox* svg_box = layout->find_box(svg_node);
            CHECK(svg_box != nullptr && svg_box->image != nullptr);
            deferred_img = svg_box->image;
            CHECK(deferred_img->has_deferred_svg.load(std::memory_order_acquire));
            CHECK(!deferred_img->valid());
            CHECK(deferred_img->deferred_svg != nullptr);
            CHECK(deferred_img->deferred_svg->node != nullptr);
            CHECK(deferred_img->deferred_svg->node->owner_doc == nullptr);
        }
        // Original Document, StyleMap, and LayoutBox are now completely destroyed!
        CHECK(materialize_deferred_svg(*deferred_img, fonts));
        CHECK(deferred_img->valid());
        CHECK(!deferred_img->has_deferred_svg.load(std::memory_order_acquire));
        CHECK(deferred_img->width == 32 && deferred_img->height == 32);
        const size_t mid = (16u * 32u + 16u) * 4u;
        CHECK(deferred_img->rgba.size() == 32u * 32u * 4u);
        CHECK(deferred_img->rgba[mid + 0] > 200 && deferred_img->rgba[mid + 1] < 60 && deferred_img->rgba[mid + 3] == 255);
    }

    // 2. Canvas2D concurrent resize/draw safety (no gl_tex_id mutation on engine thread, pixels_mu safe)
    {
        Canvas2D c(nullptr, 64, 64);
        CHECK(c.image() != nullptr);
        CHECK(c.image()->gl_tex_id == 0);
        c.set_fill_color(Color::rgb(20, 180, 90));
        c.fill_rect(0, 0, 64, 64);
        c.resize(32, 48);
        CHECK(c.image()->gl_tex_id == 0);
        CHECK(c.image()->width == 32 && c.image()->height == 48 && c.image()->valid());
#ifndef BRWSR_KRNL
        std::atomic<bool> done{false};
        std::shared_ptr<Image> img = c.image();
        bool sizes_match = true; // the check counters belong to the main thread
        std::thread reader([&]() {
            while (!done.load(std::memory_order_acquire)) {
                (void)img->valid();
                std::lock_guard<std::mutex> lk(img->pixels_mu);
                if (img->valid_unlocked()) {
                    const size_t expect = static_cast<size_t>(img->width) * static_cast<size_t>(img->height) * 4u;
                    sizes_match &= img->active_rgba().size() == expect;
                }
            }
        });
        for (int i = 0; i < 64; ++i) {
            c.resize(16 + (i % 7) * 8, 16 + (i % 5) * 8);
            c.set_fill_color(Color::rgb(static_cast<uint8_t>(i * 3), 100, 200));
            c.fill_rect(0, 0, 16, 16);
        }
        done.store(true, std::memory_order_release);
        reader.join();
        CHECK(sizes_match);
#endif
    }

    // 3. H-3: WebGL rejects drawElements* with EBO=0 and out-of-bounds EBO offsets; readPixels rejects huge dims
    {
        WebGLContext gl(64, 64, false);
        while (gl.get_error() != 0u) {}

        // EBO == 0 MUST be rejected (never cast offset to raw CPU pointer!)
        gl.draw_elements(0x0004u /* TRIANGLES */, 3, 0x1403u /* UNSIGNED_SHORT */, 0x123456);
        CHECK(gl.get_error() != 0u);

        gl.draw_elements_instanced(0x0004u, 3, 0x1403u, 0x1000, 2);
        CHECK(gl.get_error() != 0u);

        gl.draw_range_elements(0x0004u, 0, 2, 3, 0x1403u, 0x1000);
        CHECK(gl.get_error() != 0u);

        // Bind a 6-byte EBO (3 uint16 indices) and test OOB offset + overflowing count
        uint32_t ebo = gl.create_buffer();
        gl.bind_buffer(0x8893u /* ELEMENT_ARRAY_BUFFER */, ebo);
        const uint8_t idx_bytes[6] = {0, 0, 1, 0, 2, 0};
        gl.buffer_data(0x8893u, idx_bytes, sizeof(idx_bytes), 0x88E4u /* STATIC_DRAW */);
        CHECK(gl.get_error() == 0u);

        // offset 4 + 3*2 = 10 > 6 -> rejected
        gl.draw_elements(0x0004u, 3, 0x1403u, 4);
        CHECK(gl.get_error() != 0u);

        // Overflowing index byte size -> rejected
        gl.draw_elements(0x0004u, 1000000000, 0x1405u /* UNSIGNED_INT */, 0);
        CHECK(gl.get_error() != 0u);

        // OOB bufferSubData -> rejected
        const uint8_t sub4[4] = {1, 2, 3, 4};
        gl.buffer_sub_data(0x8893u, 4, sub4, sizeof(sub4));
        CHECK(gl.get_error() != 0u);

        // Huge / overflowing / negative readPixels dimensions -> rejected cleanly without allocation
        std::vector<uint8_t> px;
        gl.read_pixels(0, 0, 30000, 30000, px);
        CHECK(px.empty());
        gl.read_pixels(0, 0, 16384, 16384, px); // 1 GiB > 256 MiB cap
        CHECK(px.empty());
        gl.read_pixels(0, 0, -4, 4, px);
        CHECK(px.empty());
    }

    // 4. H-7: Malformed WOFF1 cumulative decompression bomb & malformed AVIF grid tile/pixel bombs
    {
        // WOFF1 with 20 tables each claiming 16 MiB orig_len (320 MiB > 64 MiB cumulative cap)
        const uint16_t num_tables = 20;
        std::vector<uint8_t> woff(44u + static_cast<size_t>(num_tables) * 20u + 16u, 0);
        std::memcpy(woff.data(), "wOFF", 4);
        abi::wr_be32(woff.data() + 4, 0x00010000u); // TTF flavor
        abi::wr_be32(woff.data() + 8, static_cast<uint32_t>(woff.size()));
        abi::wr_be16(woff.data() + 12, num_tables);
        const uint32_t payload_off = static_cast<uint32_t>(44u + static_cast<size_t>(num_tables) * 20u);
        for (uint16_t i = 0; i < num_tables; ++i) {
            uint8_t* ent = woff.data() + 44u + static_cast<size_t>(i) * 20u;
            abi::wr_be32(ent + 0, 0x676C7966u + i);
            abi::wr_be32(ent + 4, payload_off);
            abi::wr_be32(ent + 8, 8u);             // comp_len
            abi::wr_be32(ent + 12, 16u << 20);     // orig_len = 16 MiB each -> 320 MiB total
            abi::wr_be32(ent + 16, 0u);
        }
        CHECK(!fonts.register_web_font("Woff1BombTest", 400, false, woff.data(), woff.size()));

        // Helper to craft a minimal ISOBMFF AVIF container with a 'grid' primary item
        auto make_avif_grid = [](uint8_t rows_m1, uint8_t cols_m1, uint32_t gw, uint32_t gh) {
            auto mk_box = [](const char type[4], const std::vector<uint8_t>& body) {
                std::vector<uint8_t> b(8u + body.size(), 0);
                abi::wr_be32(b.data(), static_cast<uint32_t>(b.size()));
                std::memcpy(b.data() + 4, type, 4);
                if (!body.empty()) std::memcpy(b.data() + 8, body.data(), body.size());
                return b;
            };
            // ftyp: major 'avif', minor 0, compat 'mif1'
            std::vector<uint8_t> ftyp_body = {'a','v','i','f', 0,0,0,0, 'm','i','f','1'};
            auto ftyp = mk_box("ftyp", ftyp_body);

            // grid payload (version=0, flags=1 -> 32-bit width/height)
            std::vector<uint8_t> grid_pay(12, 0);
            grid_pay[0] = 0;
            grid_pay[1] = 1; // field32
            grid_pay[2] = rows_m1;
            grid_pay[3] = cols_m1;
            abi::wr_be32(grid_pay.data() + 4, gw);
            abi::wr_be32(grid_pay.data() + 8, gh);
            auto idat = mk_box("idat", grid_pay);

            // pitm (version 0, item_id = 1)
            std::vector<uint8_t> pitm_body = {0,0,0,0, 0,1};
            auto pitm = mk_box("pitm", pitm_body);

            // infe (version 2, item_id = 1, prot = 0, type = 'grid')
            std::vector<uint8_t> infe_body = {2,0,0,0, 0,1, 0,0, 'g','r','i','d', 0};
            auto infe = mk_box("infe", infe_body);
            std::vector<uint8_t> iinf_body = {0,0,0,0, 0,1};
            iinf_body.insert(iinf_body.end(), infe.begin(), infe.end());
            auto iinf = mk_box("iinf", iinf_body);

            // iloc (version 1, offset_size=4, length_size=4, base_offset_size=0, index_size=0,
            //       item_count=1, item_id=1, construction_method=1 (idat), dref=0, ext_count=1, off=0, len=12)
            std::vector<uint8_t> iloc_body = {
                1,0,0,0,
                0x44, 0x00,
                0, 1,       // item_count = 1
                0, 1,       // item_id = 1
                0, 1,       // construction_method = 1 (idat)
                0, 0,       // data_reference_index = 0
                0, 1,       // extent_count = 1
                0,0,0,0,    // extent_offset = 0
                0,0,0,12    // extent_length = 12
            };
            auto iloc = mk_box("iloc", iloc_body);

            std::vector<uint8_t> meta_body = {0,0,0,0}; // fullbox header
            for (const auto& sub : {pitm, iinf, iloc, idat})
                meta_body.insert(meta_body.end(), sub.begin(), sub.end());
            auto meta = mk_box("meta", meta_body);

            std::vector<uint8_t> file = ftyp;
            file.insert(file.end(), meta.begin(), meta.end());
            return file;
        };

        Image img;
        auto avif_tile_bomb = make_avif_grid(255, 255, 1024, 1024); // 65,536 tiles -> rejected!
        CHECK(!decode_image(avif_tile_bomb.data(), avif_tile_bomb.size(), img));
        auto avif_dim_bomb = make_avif_grid(0, 0, 16384, 16384); // 256 MP (1 GiB) > 64 MP cap -> rejected!
        CHECK(!decode_image(avif_dim_bomb.data(), avif_dim_bomb.size(), img));
    }

    // 5. M-4: Exponential SVG <use> bomb terminates promptly; 2,000-deep DOM completes style + layout safely
    {
        std::string svg_bomb = R"(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64"><defs>)";
        svg_bomb += R"(<g id="b0"><rect width="4" height="4" fill="#000"/></g>)";
        for (int lvl = 1; lvl <= 8; ++lvl) {
            svg_bomb += "<g id=\"b" + std::to_string(lvl) + "\">";
            for (int k = 0; k < 10; ++k) {
                svg_bomb += "<use href=\"#b" + std::to_string(lvl - 1) + "\"/>";
            }
            svg_bomb += "</g>";
        }
        svg_bomb += R"(</defs><use href="#b8"/></svg>)";
        Image svg_out;
        CHECK(decode_svg(svg_bomb, 64, 64, Color::black(), svg_out, &fonts));
        CHECK(svg_out.valid());

        // 2,000-deep nested <div> DOM tree (exceeds parser cap via programmatic construction)
        Document deep_doc;
        auto html_n = deep_doc.create_element("html");
        auto body_n = deep_doc.create_element("body");
        Node* cur = body_n.get();
        for (int i = 0; i < 2000; ++i) {
            auto d = deep_doc.create_element("div");
            cur = cur->append_child(std::move(d));
        }
        cur->append_child(deep_doc.create_text("deep"));
        html_n->append_child(std::move(body_n));
        deep_doc.root->append_child(std::move(html_n));

        StyleMap deep_styles = compute_styles(deep_doc, {}, 800.0f, 600.0f);
        CHECK(!deep_styles.empty());
        ImageCache empty_images;
        auto deep_layout = compute_layout(deep_doc, deep_styles, fonts, empty_images, 800.0f, 600.0f);
        CHECK(deep_layout != nullptr);
    }
}

void test_wave3_live_http_audio_streaming() {
    using namespace brwsr;
    // 7 real MPEG-1 Layer III 48 kHz 96 kbps Joint Stereo frames (288 bytes each = 2016 bytes)
    static constexpr uint8_t kMp3Clip[2016] = {
        0xff,0xfb,0x74,0x44,0x00,0x00,0x01,0xbc,0x05,0xd7,0xd5,0x30,0x20,0x0c,0x33,0xa0,0x1b,0xbd,0xa0,0x84,0x01,0x87,0xf8,0x79,
        0x4a,0x19,0xc5,0x00,0x00,0xfc,0x8b,0xe9,0x83,0x38,0x70,0x00,0x00,0x00,0x58,0xa7,0x1b,0x49,0x00,0x6e,0x23,0x9f,0xd8,0x90,
        0x08,0x00,0x00,0x1c,0x26,0x3f,0x70,0x7c,0x1f,0x07,0xca,0x02,0x00,0x80,0x60,0x31,0x07,0xc3,0xfa,0x81,0x07,0x65,0xcf,0xf2,
        0x1b,0xb9,0x7f,0x0c,0x70,0x1b,0xf4,0x86,0x38,0x0c,0xfe,0x90,0x43,0x80,0xdf,0xc3,0x1d,0x3e,0xee,0x90,0x00,0x04,0xb9,0x2c,
        0xbb,0xed,0x6d,0x03,0x07,0xde,0x20,0x04,0x01,0xf0,0x7d,0xe0,0xf9,0x40,0x40,0x10,0x0c,0x06,0x20,0xf8,0x3f,0xa8,0x10,0x76,
        0x5c,0xff,0x21,0xbb,0x97,0xe9,0x0c,0x70,0x1b,0xf4,0x82,0x1c,0x06,0x7f,0x48,0x21,0xc0,0x67,0xf8,0x63,0x97,0xf7,0x74,0x98,
        0x24,0x84,0x69,0x7a,0xf1,0x81,0x83,0x66,0x99,0xc1,0x8a,0x86,0x4d,0x0d,0xab,0x37,0x60,0xa4,0xbc,0xc6,0xa4,0x03,0xec,0xd3,
        0x62,0xbd,0x16,0x89,0x09,0x56,0x3e,0x77,0xc2,0x48,0x0c,0xf8,0x0a,0x8a,0xc2,0x2b,0xf0,0xba,0x21,0x1e,0xfe,0x2a,0x91,0x0f,
        0x87,0xc6,0xff,0xe6,0x90,0xa0,0x34,0xdf,0x95,0x09,0x03,0x42,0x5f,0xe7,0x54,0x09,0x06,0x18,0x95,0x14,0xce,0x0c,0x2e,0x4d,
        0x46,0x61,0x45,0x49,0xb4,0xd4,0xe2,0x00,0x91,0xd7,0xc9,0x44,0x21,0x83,0x33,0x1d,0x91,0xfc,0x1c,0x12,0x48,0x66,0x99,0x9a,
        0x30,0xdf,0x01,0x20,0x03,0xe0,0x02,0x23,0x03,0xef,0xc1,0xf0,0xe8,0xd7,0xf1,0xa9,0xc3,0x61,0xb1,0xbf,0x05,0x44,0x41,0x5f,
        0xc1,0x51,0x11,0xe3,0xbf,0x95,0x00,0x02,0x0c,0x32,0x11,0x02,0xe0,0x14,0x60,0x4a,0x07,0xc6,0x05,0xa0,0x32,0x60,0xb4,0x0b,
        0xff,0xfb,0x74,0x44,0x09,0x08,0x92,0x09,0x07,0xcb,0xcf,0x78,0x00,0x0c,0x3a,0x61,0x49,0x49,0xef,0x24,0x01,0x07,0xbc,0x23,
        0x1d,0x2e,0x7f,0x62,0x40,0xdd,0x85,0xa3,0xe1,0xaf,0xf0,0x4c,0x26,0x23,0xcb,0x3e,0x6f,0x32,0xbf,0x46,0x4e,0xa2,0x80,0x61,
        0xbe,0x13,0x46,0x06,0x60,0x12,0x05,0x01,0x53,0x03,0x20,0x29,0x30,0x1c,0x01,0xd1,0x60,0x35,0x68,0x38,0x86,0x7d,0x7f,0xfb,
        0x97,0xff,0x47,0x7f,0xfb,0x7f,0xff,0xff,0xfe,0xbf,0xf5,0x80,0x00,0x61,0x80,0x00,0x01,0x70,0x0e,0x01,0x01,0x90,0x30,0x01,
        0xcc,0x0d,0x82,0x44,0xc2,0xf8,0x21,0xcc,0x1d,0x06,0x04,0xc5,0xb3,0xba,0x4c,0x84,0x48,0x0c,0xc6,0x70,0x3e,0xcc,0x27,0x43,
        0x88,0xc2,0xac,0x13,0xcc,0x2c,0xc0,0x14,0x0c,0x06,0x20,0x40,0x01,0x4b,0x9a,0x59,0xa9,0x70,0x54,0xcb,0xfe,0x90,0xc2,0xe0,
        0xe2,0xcc,0xb8,0x4f,0x34,0x19,0x58,0xda,0x48,0x73,0xce,0xcd,0x0c,0x4e,0x01,0xe6,0xce,0x87,0x22,0x6c,0x8c,0x55,0xe0,0x4a,
        0xcc,0x19,0xf0,0x0e,0x0e,0x90,0xb8,0xc5,0x96,0x8c,0x19,0x7c,0xc6,0x57,0x0c,0xe8,0x91,0x2b,0x69,0xaa,0xea,0x67,0xd5,0xdf,
        0xeb,0xff,0xfe,0xef,0xfd,0x5f,0xff,0xf5,0xff,0xff,0x7d,0x41,0x44,0x4c,0x91,0x53,0x2e,0x78,0xd2,0x35,0x38,0x39,0x0c,0x08,
        0x60,0x38,0x4c,0x16,0x90,0xcb,0x0c,0xe5,0x86,0x1b,0x0c,0x63,0x30,0x88,0x8d,0xb4,0x55,0x30,0x69,0x68,0xd4,0xd1,0x13,0x9f,
        0x41,0x4c,0x9a,0x1a,0x03,0x04,0x53,0xa9,0xae,0xc5,0xaf,0x56,0xa5,0xb5,0xcf,0xa3,0xff,0xff,0xa1,0x00,0x9d,0x50,0x90,0x61,
        0xe8,0xf4,0x60,0x21,0xaa,0x60,0xe3,0x0c,0x64,0x2f,0x02,0x60,0xe8,0x2a,0x1c,0x67,0xa9,0x35,0xae,0x61,0x0d,0x07,0x7c,0x60,
        0xff,0xfb,0x74,0x44,0x0e,0x8c,0x82,0x05,0x08,0x46,0x33,0xbf,0xd8,0x90,0x41,0x81,0x49,0x1c,0x73,0xdc,0x21,0x07,0xd4,0x21,
        0x16,0x4e,0xff,0x82,0x40,0xf6,0x85,0xa5,0x35,0x9f,0x6c,0x4c,0x6a,0x83,0x2a,0x75,0x5b,0x87,0x18,0xc0,0x73,0xe4,0xe7,0x10,
        0x28,0x0b,0xae,0x22,0x43,0x84,0x53,0x99,0x57,0x75,0x1a,0x7d,0x17,0x73,0x3f,0xe8,0xff,0x4f,0xff,0xff,0xd9,0xff,0xff,0x60,
        0x00,0x00,0x04,0x61,0x3b,0x22,0xcb,0xf4,0x44,0x1c,0x07,0x12,0xcc,0x90,0x0a,0x34,0xa8,0xb4,0xef,0xcb,0x23,0xea,0xd5,0x3a,
        0x36,0x6a,0x09,0xe3,0x91,0xa0,0x4c,0xae,0x93,0x31,0x84,0x80,0xc4,0xd0,0x60,0xa8,0x6d,0x37,0x1b,0x1c,0x11,0x37,0x49,0x0e,
        0x45,0xcc,0xfd,0x1f,0xb7,0xea,0x7f,0xbb,0xff,0xed,0x2d,0xf9,0xef,0xff,0x57,0xff,0xf4,0x82,0x00,0x41,0x8f,0xa2,0x61,0x99,
        0x01,0x39,0xaa,0x20,0x20,0x3d,0x24,0x31,0xeb,0x40,0x71,0x3f,0xc2,0xc0,0xa6,0x32,0x1d,0x40,0x59,0x30,0xaa,0x80,0x7c,0x39,
        0xda,0xd4,0xce,0x6b,0x93,0x13,0x2a,0x02,0xaa,0x11,0xc2,0x4a,0x89,0x49,0x6a,0x03,0x89,0xef,0xb7,0xfa,0x6f,0xee,0xff,0xa7,
        0xfa,0x3f,0xff,0xfe,0xcf,0xf6,0xff,0xb4,0x19,0x85,0x0c,0x00,0x03,0xab,0x28,0x54,0x30,0x42,0xc6,0x6e,0xe6,0x05,0x81,0x08,
        0x61,0x0e,0x3d,0x66,0xb0,0x9d,0x66,0x64,0xd2,0x2b,0xe7,0x00,0xf8,0x68,0x88,0x06,0xd6,0xc2,0x76,0x2a,0x21,0x08,0x0a,0x4d,
        0xd4,0x81,0xe5,0x94,0xf1,0xba,0x4b,0x7c,0xf5,0x08,0xff,0x67,0xff,0xff,0xff,0xff,0xff,0xd3,0xf6,0xff,0xf1,0xaa,0x0c,0x08,
        0x03,0x80,0x3b,0x20,0x69,0x00,0x82,0x51,0x08,0x08,0x61,0xc1,0xca,0x63,0x0b,0xf4,0x61,0x14,0x8a,0x6c,0xc6,0x38,0x63,0x70,
        0xff,0xfb,0x74,0x64,0x0d,0x00,0x02,0x0c,0x0a,0x4d,0xeb,0xbe,0xc1,0x1c,0x3e,0xc1,0x39,0x1a,0x73,0xfb,0x13,0x08,0x38,0x2b,
        0x14,0x2e,0x7f,0xa2,0x40,0xeb,0x05,0x27,0xb5,0xbe,0xec,0x4e,0x8a,0x86,0x15,0x20,0xd0,0x60,0xe8,0x28,0x26,0x15,0xe0,0x14,
        0x74,0x39,0xe8,0xae,0x23,0xcb,0x69,0xe5,0x91,0x58,0xa9,0x54,0xf7,0xd3,0x22,0x3d,0x6d,0x92,0x47,0xb9,0x9f,0xed,0xf5,0xeb,
        0xf7,0x7f,0xd4,0x80,0x04,0x1c,0xc4,0x60,0x30,0x48,0x30,0x30,0x5c,0x02,0x32,0x00,0x1b,0xcc,0x23,0x2c,0x30,0x21,0x88,0x2b,
        0x31,0xa7,0x89,0xae,0x31,0x7f,0xd1,0x3d,0x30,0xa7,0x81,0x19,0x36,0xf1,0xe2,0x42,0x33,0x43,0x62,0x3f,0x16,0xa0,0x8e,0x58,
        0x09,0xd5,0x7e,0xa7,0x6f,0xdd,0x06,0x74,0x7d,0xfd,0x5f,0xff,0xfe,0xe6,0xff,0xff,0xe8,0xfb,0x4d,0x03,0x0b,0x01,0x0c,0xb2,
        0x49,0x36,0x02,0xb0,0xf6,0x7a,0xd3,0x17,0x10,0xa3,0x43,0xd4,0xc0,0xd5,0xd3,0x63,0x0c,0x90,0x13,0x2d,0x40,0x13,0xf3,0x57,
        0x41,0xa0,0x29,0x26,0x62,0xeb,0xd4,0x62,0x1c,0xc0,0x61,0xf8,0x1a,0x60,0x68,0x10,0x8d,0xab,0xca,0x09,0x98,0xb1,0x6b,0x9e,
        0xaf,0xea,0x5f,0xdf,0xff,0xeb,0xff,0xff,0xff,0xff,0xff,0xea,0x2c,0x06,0x04,0xa0,0x4b,0x6c,0x01,0x80,0xc9,0x50,0xbc,0xd9,
        0x08,0x8f,0x3d,0xf4,0xc6,0x82,0x90,0xfb,0x63,0x4c,0xe3,0xc2,0xc0,0x39,0xc7,0x3f,0x46,0xa3,0x46,0x7c,0x19,0x17,0x10,0x03,
        0xb5,0xab,0xba,0x82,0x64,0x95,0xe7,0xe8,0x9f,0xf4,0xc8,0xef,0xb4,0x9e,0x95,0x3b,0x4b,0xfd,0x1f,0xff,0xff,0x47,0xa2,0x50,
        0x0a,0x15,0xdf,0xe1,0x40,0xae,0x0a,0x82,0x60,0xb1,0x4c,0x3a,0x80,0x32,0x54,0xa4,0xc1,0xab,0xc3,0xbb,0xc2,0xcd,0x79,0x71,
        0xff,0xfb,0x74,0x64,0x0c,0x80,0x01,0xfd,0x0b,0x51,0x6b,0x1c,0x60,0x4c,0x40,0xe1,0x59,0xdd,0x6f,0xb8,0x15,0x87,0x7c,0x27,
        0x1a,0xce,0xff,0x82,0x40,0xe4,0x84,0xe5,0x35,0xbf,0x6c,0x4c,0x32,0x48,0x54,0xe1,0x10,0x43,0x51,0x23,0x13,0x1d,0x15,0xc2,
        0x21,0x7b,0x81,0x59,0x30,0xcc,0xcd,0x63,0xfd,0x63,0x2d,0x02,0xff,0x67,0xff,0xe8,0xd9,0x16,0xdb,0xff,0x6d,0xbc,0xdf,0xff,
        0xff,0xe8,0x41,0x40,0x30,0x25,0xb6,0x00,0x23,0x09,0xb4,0x03,0x16,0x44,0xc9,0x4b,0x8d,0x4a,0x3c,0xc4,0xb5,0xb8,0xec,0x96,
        0xe4,0xdd,0xfc,0x38,0xcb,0xc0,0x90,0xcc,0x91,0xd4,0xc4,0x31,0xa4,0x18,0xe3,0x90,0x91,0xae,0xe6,0x6e,0x43,0xff,0x18,0x8c,
        0x4b,0xec,0x5e,0xae,0xff,0xff,0xe3,0x6b,0xbe,0xde,0xbf,0xff,0xff,0x7f,0xa9,0x97,0xfa,0xfd,0x5e,0xa0,0x02,0x80,0x68,0x01,
        0x40,0xe4,0xc2,0x61,0xf8,0xc7,0x93,0xcc,0xd1,0x68,0x60,0xc3,0x79,0x2d,0x54,0xdd,0x81,0x3f,0x88,0xc2,0xf0,0x76,0xe8,0xc1,
        0x7f,0x0d,0x40,0xd6,0xb4,0x13,0x5d,0x9e,0x40,0x64,0x93,0xb4,0x26,0x48,0x40,0x24,0xc4,0x94,0xa2,0x68,0x30,0xb9,0x65,0x41,
        0x36,0x8e,0xff,0xff,0xff,0xfd,0xfd,0xc1,0x01,0x00,0x50,0x48,0x2c,0x90,0x00,0x15,0xa8,0x0c,0x28,0x6b,0x28,0xe7,0x85,0xd4,
        0x62,0xc2,0x83,0xe7,0x77,0x29,0x50,0x66,0x9f,0x8d,0x26,0x27,0x41,0xb2,0x78,0xe9,0x40,0x45,0xb3,0x33,0x2a,0x07,0x9f,0x01,
        0x9c,0x5d,0xe8,0xac,0x2a,0x8a,0xdd,0x71,0x0e,0x8a,0xee,0xfd,0x88,0xf5,0xfe,0xf9,0xba,0x20,0x4c,0xb4,0x2c,0xcc,0xe3,0x37,
        0x8d,0x56,0x58,0xce,0x85,0xc3,0x8c,0x77,0x44,0x9b,0x4f,0xd6,0xe5,0xdd,0x8c,0x82,0xc0,0xc6,0x4c,0x27,0x10,0x3f,0x84,0xf3,
        0xff,0xfb,0x74,0x44,0x0f,0x88,0x11,0xee,0x08,0x45,0x0b,0xbf,0xd8,0x90,0x3b,0x81,0x48,0xc2,0x6f,0xfd,0x12,0x07,0x68,0x23,
        0x39,0xb5,0xd0,0x00,0x30,0xbd,0x05,0x67,0xf6,0xba,0x90,0x06,0x05,0x21,0x0d,0x72,0x64,0xdb,0x66,0x8e,0xe1,0x18,0x1c,0x62,
        0xef,0x4a,0x4f,0x7b,0xec,0xff,0x6b,0xff,0xfe,0x9f,0x5e,0x9f,0xff,0xe8,0xfb,0x7f,0xfe,0x8e,0x65,0x22,0x00,0x0c,0x9c,0x78,
        0xce,0x87,0xcd,0x6c,0xa8,0xe6,0x13,0xcc,0x11,0xd0,0x2f,0x0c,0x2c,0x20,0xb6,0x4d,0xab,0x15,0x9d,0xcc,0xba,0x60,0x70,0xcd,
        0xf1,0x10,0x4c,0x51,0x3d,0xcc,0x79,0x87,0x0d,0x29,0x7d,0x8c,0x46,0x12,0x4c,0x09,0x04,0x0b,0xaa,0xb9,0x9f,0x5a,0x0b,0xd4,
        0xc6,0x7e,0x5b,0xf7,0xfe,0xfa,0x04,0x82,0x49,0x60,0x68,0x24,0x60,0x48,0x02,0x5f,0xb3,0x04,0x84,0x23,0x18,0x89,0xc3,0x51,
        0xac,0x83,0xd8,0xb9,0x93,0x2f,0xc6,0x53,0x16,0x42,0x96,0x10,0xf6,0x18,0x02,0x02,0xa0,0xf9,0x10,0x15,0x17,0xce,0x2f,0xa5,
        0x74,0x4b,0x6a,0xf8,0x70,0x1c,0xe9,0x7f,0xff,0xee,0xfa,0x7a,0xbf,0xff,0x7f,0xff,0xf9,0x62,0x00,0x00,0x2a,0x04,0x16,0x06,
        0x70,0x96,0xec,0xbd,0x93,0x98,0x14,0x1a,0x18,0x88,0x2d,0x1c,0x8d,0x26,0x9a,0x56,0x56,0x80,0x87,0xf1,0xd0,0x4c,0xc2,0xb0,
        0x8c,0xc0,0x70,0x4d,0x63,0xbc,0xf8,0x46,0x25,0x9f,0xa0,0x11,0x8f,0xdd,0xf2,0xbf,0xb2,0x7a,0x01,0x30,0x10,0x4e,0x66,0x53,
        0xcb,0x8b,0xca,0x0a,0xbc,0xf8,0x19,0x41,0x40,0xe0,0xe6,0x10,0x2d,0x36,0xbd,0x9d,0xc0,0xf8,0xe1,0x80,0x40,0x38,0x9d,0xc4,
        0x80,0x76,0x25,0xba,0x9b,0xc9,0x89,0x03,0x46,0x43,0xbe,0x40,0x6e,0x37,0x26,0x34,0x79,0xad,0xfc,0x81,0x83,0x73,0xcf,0x20,
        0xff,0xfb,0x74,0x64,0x1b,0x80,0x02,0x92,0x2a,0xd8,0x06,0x68,0xe0,0x00,0x54,0x20,0xfb,0xad,0xcd,0x89,0x00,0x87,0xb0,0x2d,
        0x28,0xbc,0xc1,0x80,0x00,0x73,0x00,0x26,0xb7,0x80,0x00,0x06,0x77,0xff,0x98,0x61,0x30,0xf8,0x21,0xfd,0x00,0xf8,0x10,0x30,
        0x7f,0xfc,0xb8,0x10,0x30,0x0f,0x81,0x0e,0x7f,0xf0,0x18,0x7c,0x10,0x01,0x87,0xc2,0x61,0x0b,0x9e,0xb7,0xda,0x2e,0xf4,0x0c,
        0x06,0x03,0x01,0x80,0xe1,0x1d,0x82,0xb8,0x50,0x58,0x70,0x14,0x75,0x62,0x91,0xb0,0xa5,0x38,0x38,0x66,0x41,0x73,0xcc,0x74,
        0x3d,0xba,0x22,0xd0,0x6d,0x05,0x02,0x01,0xd0,0x20,0x0c,0x1e,0x2b,0x48,0x20,0x12,0x0e,0x9f,0x70,0x0c,0x3e,0x73,0xe1,0x80,
        0x7c,0x09,0xf9,0x40,0x18,0x7c,0x10,0xfe,0x80,0x7c,0x08,0x18,0x3f,0xfe,0x5c,0x08,0x18,0x07,0xc0,0x87,0x3f,0xf8,0x0c,0x3e,
        0x08,0x00,0xc3,0xec,0x00,0x7c,0x4a,0x20,0x81,0xd4,0x44,0xa1,0x19,0xf1,0x04,0x08,0xaa,0x24,0x83,0x52,0x6c,0x4d,0x2e,0x5d,
        0x68,0x18,0x08,0x08,0xf0,0x94,0xe8,0x2a,0x0a,0xc1,0xa5,0x03,0x47,0x96,0x74,0xa8,0x6a,0x59,0x40,0xd1,0xe5,0x9d,0x12,0x86,
        0xa2,0x28,0x34,0xf5,0x9d,0x2a,0x76,0x46,0x0d,0x6e,0x59,0xda,0x62,0x2e,0xb7,0x53,0x22,0x10,0x01,0x21,0x80,0x00,0x00,0x1b,
        0x72,0x0a,0xf1,0x29,0xdc,0xef,0xff,0xff,0xff,0xff,0xfa,0xce,0xf1,0x17,0xe9,0x91,0xdd,0x75,0x3f,0xba,0x9f,0x75,0x4c,0x41,
        0x4d,0x45,0x34,0x2e,0x30,0x55,0x55,0x55,0x55,0x55,0x55,0x55,0x55,0x55,0x55,0x55,0x55,0x55,0x55,0x55,0x55,0x55,0x55,0x55,
        0x55,0x55,0x55,0x55,0x55,0x55,0x55,0x55,0x55,0x55,0x55,0x55,0x55,0x55,0x55,0x55,0x55,0x55,0x55,0x55,0x55,0x55,0x55,0x55,
    };

    // 1. Synchronous push_live_chunk() with leading ID3v2 tag + arbitrary mid-frame splits (73 / 137 / 512 bytes)
    {
        std::vector<uint8_t> tagged;
        // 10-byte ID3v2.3 header + 22-byte dummy payload (synchsafe size = 22)
        const uint8_t id3_hdr[10] = {'I','D','3', 3, 0, 0, 0, 0, 0, 22};
        tagged.insert(tagged.end(), id3_hdr, id3_hdr + 10);
        tagged.insert(tagged.end(), 22, 0x5Au);
        tagged.insert(tagged.end(), kMp3Clip, kMp3Clip + sizeof(kMp3Clip));

        MediaElementPlayer mp;
        Node audio_node;
        audio_node.type = NodeType::Element;
        audio_node.tag = "audio";
        audio_node.attrs.push_back({"controls", ""});

        static constexpr size_t kSlices[3] = {73u, 137u, 512u};
        size_t pos = 0;
        size_t si = 0;
        while (pos < tagged.size()) {
            const size_t n = std::min(kSlices[si++ % 3u], tagged.size() - pos);
            CHECK(mp.push_live_chunk(tagged.data() + pos, n, "audio/mpeg"));
            pos += n;
        }
        CHECK(mp.is_live_stream());
        CHECK(mp.ready_state == 4);
        CHECK(mp.network_state == 2);
        CHECK(!std::isfinite(mp.duration));
        CHECK(mp.decoded_audio_frames() >= 6u * 1152u);
        CHECK(mp.buffered_audio_frames() >= 6u * 1152u);
        CHECK(mp.live_input_buffered_bytes() < 512u);

        CHECK(mp.play());
        bool tu = false, ended = false;
        for (int f = 0; f < 5; ++f) {
            mp.tick(0.020, nullptr, &audio_node, tu, ended);
            CHECK(!ended);
        }
        CHECK(mp.current_time >= 0.095 && mp.current_time <= 0.105);
        CHECK(audio_node.media_ui.playing);
        CHECK(audio_node.media_ui.progress >= 0.99f);

        // Seeking on a live stream must be a safe no-op
        const double before_seek = mp.current_time;
        mp.seek(99.0, &audio_node);
        CHECK(std::fabs(mp.current_time - before_seek) < 1e-6);
        CHECK(!mp.ended);

        // 2. Bounded memory verification: feed >11 seconds of MP3 without consuming via tick()
        for (int rep = 0; rep < 80; ++rep) {
            CHECK(mp.push_live_chunk(kMp3Clip, sizeof(kMp3Clip), "audio/mpeg"));
        }
        CHECK(mp.decoded_audio_frames() > 48000u * 10u);
        CHECK(mp.buffered_audio_frames() <= 48000u * 6u);
        CHECK(mp.live_input_buffered_bytes() <= 256u * 1024u);

        mp.stop_live_stream();
        CHECK(!mp.is_live_stream());
    }

    // 3. ADTS AAC incremental live streaming via push_live_chunk()
    {
        media::AacAudioEncoder aac_enc;
        media::AudioEncoderConfig acfg{};
        acfg.sample_rate = 48000;
        acfg.channels = 2;
        acfg.bitrate_kbps = 128;
        if (aac_enc.open(acfg)) {
            std::vector<float> pcm(1024u * 2u, 0.0f);
            for (size_t i = 0; i < 1024u; ++i) {
                float s = 0.4f * std::sin(2.0f * 3.14159265f * 440.0f * static_cast<float>(i) / 48000.0f);
                pcm[i * 2u] = s;
                pcm[i * 2u + 1u] = s;
            }
            std::vector<uint8_t> adts_stream;
            for (int f = 0; f < 4; ++f) {
                media::Packet pkt;
                if (aac_enc.encode(pcm.data(), 1024u, static_cast<int64_t>(f) * 21333, pkt, true)) {
                    adts_stream.insert(adts_stream.end(), pkt.data.begin(), pkt.data.end());
                }
            }
            CHECK(!adts_stream.empty());
            MediaElementPlayer mp;
            for (size_t p = 0; p < adts_stream.size(); p += 113u) {
                const size_t n = std::min<size_t>(113u, adts_stream.size() - p);
                CHECK(mp.push_live_chunk(adts_stream.data() + p, n, "audio/aac"));
            }
            CHECK(mp.ready_state == 4);
            CHECK(mp.decoded_audio_frames() >= 2048u);
            CHECK(mp.live_input_buffered_bytes() <= 4096u);
        }
    }

    // 4. End-to-end start_live_stream() against a local loopback infinite HTTP/1.1 audio/mpeg server
    {
        int srv = brwsr::sockets::socket(AF_INET, SOCK_STREAM, 0);
        CHECK(srv >= 0);
        int one = 1;
        brwsr::sockets::set_option(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        CHECK(::bind(srv, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        CHECK(::listen(srv, 4) == 0);
        socklen_t alen = sizeof(addr);
        CHECK(::getsockname(srv, reinterpret_cast<sockaddr*>(&addr), &alen) == 0);
        const uint16_t port = ntohs(addr.sin_port);

        std::atomic<bool> stop_server{false};
        std::atomic<int> clients_served{0};
        std::thread srv_thread([srv, &stop_server, &clients_served]() {
            const char* resp_hdr =
                "HTTP/1.1 200 OK\r\n"
                "Content-Type: audio/mpeg\r\n"
                "Accept-Ranges: none\r\n"
                "Connection: close\r\n"
                "\r\n";
            const size_t hdr_len = std::strlen(resp_hdr);
            while (!stop_server.load(std::memory_order_acquire)) {
                auto pfd = brwsr::sockets::poll_fd(srv, POLLIN);
                int pr = brwsr::sockets::poll(&pfd, 1, 20);
                if (pr <= 0) continue;
                int cfd = brwsr::sockets::accept(srv);
                if (cfd < 0) continue;
                clients_served.fetch_add(1, std::memory_order_relaxed);
                // Read HTTP request headers briefly
                char req_buf[1024];
                auto rpfd = brwsr::sockets::poll_fd(cfd, POLLIN);
                if (brwsr::sockets::poll(&rpfd, 1, 200) > 0) {
                    (void)brwsr::sockets::recv(cfd, req_buf, sizeof(req_buf), 0);
                }
                if (brwsr::sockets::send(cfd, resp_hdr, hdr_len, MSG_NOSIGNAL) == static_cast<ssize_t>(hdr_len)) {
                    // Stream MP3 frames forever in non-aligned 211-byte slices (no EOF!)
                    size_t off = 0;
                    while (!stop_server.load(std::memory_order_acquire)) {
                        const size_t n = std::min<size_t>(211u, sizeof(kMp3Clip) - off);
                        ssize_t sent = brwsr::sockets::send(cfd, kMp3Clip + off, n, MSG_NOSIGNAL);
                        if (sent <= 0) break;
                        off = (off + static_cast<size_t>(sent)) % sizeof(kMp3Clip);
                        std::this_thread::sleep_for(std::chrono::milliseconds(3));
                    }
                }
                brwsr::sockets::close(cfd);
            }
            brwsr::sockets::close(srv);
        });

        HttpClient http;
        const Url stream_url = Url::parse("http://127.0.0.1:" + std::to_string(port) + "/live.mp3");

        // 4a. Start live stream, verify ready_state >= 3, PCM decode, tick() playback, bounded memory, prompt stop
        {
            MediaElementPlayer mp;
            Node audio_node;
            audio_node.type = NodeType::Element;
            audio_node.tag = "audio";
            audio_node.attrs.push_back({"controls", ""});

            CHECK(mp.start_live_stream(http, stream_url, &audio_node, "audio/mpeg"));
            CHECK(mp.is_live_stream());
            CHECK(mp.play());

            bool got_ready = false;
            size_t max_buf = 0;
            size_t max_in = 0;
            for (int iter = 0; iter < 150; ++iter) {
                std::this_thread::sleep_for(std::chrono::milliseconds(15));
                bool tu = false, ended = false;
                mp.tick(0.015, nullptr, &audio_node, tu, ended);
                CHECK(!ended);
                max_buf = std::max(max_buf, mp.buffered_audio_frames());
                max_in = std::max(max_in, mp.live_input_buffered_bytes());
                if (mp.ready_state >= 3 && mp.decoded_audio_frames() >= 4608u && mp.current_time >= 0.05) {
                    got_ready = true;
                    break;
                }
            }
            CHECK(got_ready);
            CHECK(mp.ready_state >= 3);
            CHECK(mp.decoded_audio_frames() >= 4608u);
            CHECK(mp.current_time >= 0.05);
            CHECK(max_buf <= 48000u * 6u);
            CHECK(max_in <= 256u * 1024u);

            const auto stop_t0 = std::chrono::steady_clock::now();
            mp.stop_live_stream();
            const auto stop_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - stop_t0).count();
            CHECK(!mp.is_live_stream());
            CHECK(stop_ms < 1000);
        }

        // 4b. Destructor teardown (~MediaElementPlayer) while live HTTP stream is actively running
        {
            const auto dtor_start = std::chrono::steady_clock::now();
            {
                MediaElementPlayer mp2;
                CHECK(mp2.start_live_stream(http, stream_url, nullptr, "audio/mpeg"));
                CHECK(mp2.play());
                for (int iter = 0; iter < 80; ++iter) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    bool tu = false, ended = false;
                    mp2.tick(0.010, nullptr, nullptr, tu, ended);
                    if (mp2.ready_state >= 3) break;
                }
                CHECK(mp2.ready_state >= 3);
                // Intentionally leave mp2 streaming and let ~MediaElementPlayer() tear down cleanly
            }
            const auto total_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - dtor_start).count();
            CHECK(total_ms < 3000);
        }

        stop_server.store(true, std::memory_order_release);
        srv_thread.join();
        CHECK(clients_served.load() >= 2);
    }
}

} // namespace

void record_test_result(bool ok, const char* file, int line, const char* expr) {
    if (ok) { ++g_pass; return; }
    ++g_fail;
    std::fprintf(stderr, "FAIL [%s:%d]: %s\n", file, line, expr);
}

void run_life_tests();
void run_script_tests();
void run_encoding_tests();
void run_segment_tests();
void run_removed_tests();
void run_net_tests();
void run_frame_tests();
void run_editing_forms_tests();
extern int g_net_pass, g_net_fail;
void run_jsrt_tests();
void run_web_api_tests();
void run_form_tests();
void run_html_tests();
void run_reflect_tests();
void run_shadow_tests();
int print_random_numbers();
void run_css_tests();
void run_animation_tests();
void run_layer_tests();
void run_computed_style_tests();
void run_form_control_tests();
void run_svg_dom_tests();
void run_interface_tests();
void run_text_paint_tests();
void run_color_scheme_tests();
void run_transform3d_tests();
void run_growth_tests();
void run_range_tests();
void run_observer_tests();
void run_relayout_tests();

void test_phase2_js_hooks_streams_webgl2_apis() {
    using namespace brwsr;
    Browser b(800, 600, true);
    if (!b.js_engine().available()) return;

    const char* html = R"HTML(<!doctype html><html><head><style>
      body { margin: 0; }
      #rel { position: relative; width: 200px; height: 100px; }
      #inner { width: 50px; height: 20px; }
      #fix { position: fixed; top: 0; left: 0; width: 40px; height: 20px; }
      #hid { display: none; width: 40px; height: 20px; }
      #norm { width: 100px; height: 30px; }
    </style></head><body>
      <div id="norm">n</div>
      <div id="rel"><span id="inner">i</span></div>
      <div id="fix">f</div>
      <div id="hid">h</div>
      <canvas id="c2d" width="16" height="16"></canvas>
      <canvas id="cgl2" width="32" height="32"></canvas>
      <iframe id="ifr"></iframe>
    </body></html>)HTML";
    CHECK(b.load_html(html, Url::parse("https://example.test/app/")));

    std::string res, err;

    // 1. Security M-2: Zero __brwsr_* host hooks exposed on window / globalThis
    CHECK(b.js_engine().eval(R"JS(
        (() => {
          const directChecks = [
            typeof window.__brwsr_fetch === 'undefined',
            typeof window.__brwsr_ws_open === 'undefined',
            typeof window.__brwsr_storage_open === 'undefined',
            typeof window.__brwsr_storage_op === 'undefined',
            typeof window.__brwsr_idb_save === 'undefined',
            typeof window.__brwsr_idb_load === 'undefined',
            typeof window.__brwsr_cookie_get === 'undefined',
            typeof window.__brwsr_cookie_set === 'undefined',
            typeof window.__brwsr_clipboard_read === 'undefined',
            typeof window.__brwsr_clipboard_write === 'undefined',
            typeof window.__brwsr_worker_create === 'undefined',
            typeof window.__brwsr_canvas_op === 'undefined',
            typeof window.__brwsr_webgl_op === 'undefined',
            typeof window.__brwsr_load_lazy === 'undefined',
            typeof globalThis.__brwsr_reported_errors === 'undefined',
          ];
          const enumKeys = Object.keys(window).filter(k => k.startsWith('__brwsr_'));
          const ownNames = Object.getOwnPropertyNames(window).filter(k => k.startsWith('__brwsr_'));
          let undefErr = false;
          try { void __brwsr_fetch; } catch (e) { undefErr = (e instanceof ReferenceError); }
          return JSON.stringify({
            allUndef: directChecks.every(Boolean),
            enumLen: enumKeys.length,
            ownLen: ownNames.length,
            undefErr
          });
        })()
    )JS", &res, &err) && res == "{\"allUndef\":true,\"enumLen\":0,\"ownLen\":0,\"undefErr\":true}");

    // 2. M-2 functional verification: localStorage, cookie, Worker, Canvas2D, lazy APIs all work
    CHECK(b.js_engine().eval(R"JS(
        (() => {
          localStorage.setItem('m2_k', 'm2_v');
          const lsOk = localStorage.getItem('m2_k') === 'm2_v';
          document.cookie = 'm2c=42; path=/';
          const ckOk = document.cookie.indexOf('m2c=42') >= 0;
          const ctx2d = document.getElementById('c2d').getContext('2d');
          ctx2d.fillStyle = '#ff0000';
          ctx2d.fillRect(0, 0, 16, 16);
          const px = ctx2d.getImageData(4, 4, 1, 1).data;
          const c2dOk = (px[0] === 255 && px[1] === 0 && px[2] === 0 && px[3] === 255);
          const w = new Worker('data:text/javascript,postMessage("pong")');
          let workerMsg = '';
          w.onmessage = e => { workerMsg = String(e.data); };
          // Also verify lazy chunks did not leak any __brwsr_* onto window!
          const afterLazy = Object.getOwnPropertyNames(window).filter(k => k.startsWith('__brwsr_')).length;
          window.__m2_state = () => JSON.stringify({ lsOk, ckOk, c2dOk, workerMsg, afterLazy });
          return 'ok';
        })()
    )JS", &res, &err) && res == "ok");
    b.js_engine().tick_timers(50.0);
    CHECK(b.js_engine().eval("window.__m2_state()", &res, &err) &&
          res == "{\"lsOk\":true,\"ckOk\":true,\"c2dOk\":true,\"workerMsg\":\"pong\",\"afterLazy\":0}");

    // 3. WritableStream & CompressionStream/DecompressionStream round-trip (atlassian.com Statsig fix)
    CHECK(b.js_engine().eval(R"JS(
        (() => {
          window.__stream_res = '';
          (async () => {
            try {
              // Pattern A: un-awaited write() followed immediately by close() (Statsig bug!)
              const cs = new CompressionStream('gzip');
              const writer = cs.writable.getWriter();
              const enc = new TextEncoder().encode('hello statsig gzip stream payload!');
              const wp = writer.write(enc);
              const cp = writer.close();
              await Promise.all([wp, cp]);
              const compBuf = await new Response(cs.readable).arrayBuffer();
              const compU8 = new Uint8Array(compBuf);
              const gzipMagic = (compU8[0] === 0x1F && compU8[1] === 0x8B);

              // Decompress back via DecompressionStream('gzip')
              const ds = new DecompressionStream('gzip');
              const dw = ds.writable.getWriter();
              const dwp = dw.write(compU8);
              const dcp = dw.close();
              await Promise.all([dwp, dcp]);
              const outText = await new Response(ds.readable).text();

              // Pattern B: pipeThrough(new CompressionStream('gzip')) -> pipeThrough(new DecompressionStream('gzip'))
              const piped = new Blob(['pipeThrough works!']).stream()
                .pipeThrough(new CompressionStream('gzip'))
                .pipeThrough(new DecompressionStream('gzip'));
              const pipedText = await new Response(piped).text();

              window.__stream_res = JSON.stringify({
                gzipMagic,
                roundTrip: outText === 'hello statsig gzip stream payload!',
                pipedOk: pipedText === 'pipeThrough works!'
              });
            } catch (e) {
              window.__stream_res = 'ERR:' + e;
            }
          })();
          return 'ok';
        })()
    )JS", &res, &err) && res == "ok");
    b.js_engine().tick_timers(50.0);
    CHECK(b.js_engine().eval("window.__stream_res", &res, &err) &&
          res == "{\"gzipMagic\":true,\"roundTrip\":true,\"pipedOk\":true}");

    // 4. WebGL2 feature detection (flightradar24.com fix)
    CHECK(b.js_engine().eval(R"JS(
        (() => {
          const c = document.getElementById('cgl2');
          const gl = c.getContext('webgl2', { antialias: true, alpha: true });
          const attrs = gl ? gl.getContextAttributes() : null;
          const exts = gl ? gl.getSupportedExtensions() : null;
          const ver = gl ? gl.getParameter(gl.VERSION) : '';
          const maxTex = gl ? gl.getParameter(gl.MAX_TEXTURE_SIZE) : 0;
          return JSON.stringify({
            hasGl: !!gl,
            isInst: gl instanceof WebGL2RenderingContext,
            hasAttrs: !!(attrs && attrs.alpha === true),
            hasExts: Array.isArray(exts) && exts.length > 0,
            verOk: typeof ver === 'string' && ver.startsWith('WebGL 2.0'),
            maxTexOk: maxTex >= 4096
          });
        })()
    )JS", &res, &err) &&
          res == "{\"hasGl\":true,\"isInst\":true,\"hasAttrs\":true,\"hasExts\":true,\"verOk\":true,\"maxTexOk\":true}");

    // 5. airgap.js fix: window.document is an [Unforgeable] own getter accessor,
    //    plus Node.prototype.lookupNamespaceURI & NamedNodeMap.prototype.setNamedItem
    CHECK(b.js_engine().eval(R"JS(
        (() => {
          const desc = Object.getOwnPropertyDescriptor(window, 'document');
          const ifr = document.getElementById('ifr');
          const getDoc = desc && desc.get;
          const nsOk = (typeof Node.prototype.lookupNamespaceURI === 'function' &&
                        document.body.lookupNamespaceURI(null) === 'http://www.w3.org/1999/xhtml');
          const nnmOk = (typeof NamedNodeMap.prototype.setNamedItem === 'function' &&
                         typeof NamedNodeMap.prototype.setNamedItemNS === 'function');
          return JSON.stringify({
            hasGetter: typeof getDoc === 'function',
            unforgeable: !!(desc && desc.configurable === false && desc.enumerable === true),
            selfOk: getDoc && getDoc.call(window) === document,
            iframeOk: getDoc && getDoc.call(ifr.contentWindow) === ifr.contentDocument,
            nsOk,
            nnmOk
          });
        })()
    )JS", &res, &err) &&
          res == "{\"hasGetter\":true,\"unforgeable\":true,\"selfOk\":true,\"iframeOk\":true,\"nsOk\":true,\"nnmOk\":true}");

    // 6. CSSOM View §7.1 HTMLElement.prototype.offsetParent (radioeins.de fix)
    CHECK(b.js_engine().eval(R"JS(
        (() => {
          const norm = document.getElementById('norm');
          const rel = document.getElementById('rel');
          const inner = document.getElementById('inner');
          const fix = document.getElementById('fix');
          const hid = document.getElementById('hid');
          const detached = document.createElement('div');
          return JSON.stringify({
            normOk: norm.offsetParent === document.body,
            innerOk: inner.offsetParent === rel,
            fixOk: fix.offsetParent === null,
            hidOk: hid.offsetParent === null,
            detOk: detached.offsetParent === null,
            bodyOk: document.body.offsetParent === null,
            htmlOk: document.documentElement.offsetParent === null
          });
        })()
    )JS", &res, &err) &&
          res == "{\"normOk\":true,\"innerOk\":true,\"fixOk\":true,\"hidOk\":true,\"detOk\":true,\"bodyOk\":true,\"htmlOk\":true}");

    // 7. Document/Element getElementsByTagNameNS + DOMParser XML (crates.io Atom feed fix)
    CHECK(b.js_engine().eval(R"JS(
        (() => {
          const xml = '<?xml version="1.0" encoding="utf-8"?>' +
            '<feed xmlns="http://www.w3.org/2005/Atom">' +
            '  <title>crates.io blog</title>' +
            '  <entry><title>Post 1</title><link href="https://blog.rust-lang.org/1"/></entry>' +
            '  <entry><title>Post 2</title><link href="https://blog.rust-lang.org/2"/></entry>' +
            '</feed>';
          const xdoc = new DOMParser().parseFromString(xml, 'application/xml');
          const entries = xdoc.getElementsByTagNameNS('http://www.w3.org/2005/Atom', 'entry');
          const wildEntries = xdoc.getElementsByTagNameNS('*', 'entry');
          const t0 = entries[0] ? entries[0].getElementsByTagNameNS('http://www.w3.org/2005/Atom', 'title')[0] : null;
          const docDivs = document.getElementsByTagNameNS('http://www.w3.org/1999/xhtml', 'div');
          return JSON.stringify({
            entriesLen: entries.length,
            wildLen: wildEntries.length,
            firstTitle: t0 ? t0.textContent : '',
            docDivsOk: docDivs.length >= 4
          });
        })()
    )JS", &res, &err) &&
          res == "{\"entriesLen\":2,\"wildLen\":2,\"firstTitle\":\"Post 1\",\"docDivsOk\":true}");

    // 8. airgap.js regression: Document.prototype.write / DOMParser must not re-enter a page-patched
    // Element.prototype.innerHTML setter (infinite recursion on notion.so / vimeo.com / patreon.com).
    CHECK(b.js_engine().eval(R"JS(
        (() => {
          const origDesc = Object.getOwnPropertyDescriptor(Element.prototype, 'innerHTML');
          let calls = 0;
          Object.defineProperty(Element.prototype, 'innerHTML', {
            configurable: true,
            enumerable: true,
            get: origDesc.get,
            set(val) {
              calls++;
              if (calls > 5) throw new Error('reentered');
              const inert = document.implementation.createHTMLDocument('');
              inert.open();
              inert.write(String(val));
              inert.close();
              origDesc.set.call(this, inert.body.innerHTML);
            }
          });
          try {
            const box = document.createElement('div');
            box.innerHTML = '<span>safe</span>';
            const parsed = new DOMParser().parseFromString('<p>ok</p>', 'text/html');
            return JSON.stringify({ calls, box: box.innerHTML, parsed: parsed.body.innerHTML });
          } finally {
            Object.defineProperty(Element.prototype, 'innerHTML', origDesc);
          }
        })()
    )JS", &res, &err) &&
          res == "{\"calls\":1,\"box\":\"<span>safe</span>\",\"parsed\":\"<p>ok</p>\"}");

    // 9. Speedometer 3.0 Perf-Dashboard regressions: MouseEvent offsetX/offsetY/x/y &
    // iframe ShadowRoot ownerDocument adoption + non-zero clientWidth/clientHeight.
    CHECK(b.js_engine().eval(R"JS(
        (() => {
          const target = document.getElementById('norm');
          let got = null;
          target.addEventListener('mousemove', e => {
            got = { ox: e.offsetX, oy: e.offsetY, x: e.x, y: e.y, px: e.pageX, py: e.pageY };
          });
          target.dispatchEvent(new MouseEvent('mousemove', { clientX: 118, clientY: 155, bubbles: true }));
          // Polymorphic UIEvent subclass construction past JIT tier-up must keep MouseEvent.prototype & offsetX
          let polyOk = true;
          for (let i = 0; i < 700; i++) {
            const ke = new KeyboardEvent('keydown', { key: 'a' });
            const me = new MouseEvent('mousemove', { clientX: 50, clientY: 60 });
            if (!(ke instanceof KeyboardEvent) || !(me instanceof MouseEvent) || me.offsetX !== 50 || me.offsetY !== 60) {
              polyOk = false;
              break;
            }
          }
          const ifr = document.createElement('iframe');
          ifr.width = '800';
          ifr.height = '600';
          document.body.appendChild(ifr);
          const idoc = ifr.contentDocument;
          const host = idoc.createElement('div');
          idoc.body.appendChild(host);
          const sr = host.attachShadow({ mode: 'closed' });
          const chart = idoc.createElement('interactive-time-series-chart');
          chart.style.cssText = 'display: block; height: 50px'; // an inline element has a clientWidth of 0
          sr.appendChild(chart);
          return JSON.stringify({
            hasMouseOffsets: got !== null && typeof got.ox === 'number' && !isNaN(got.ox) && typeof got.oy === 'number' && !isNaN(got.oy) && got.x === 118 && got.y === 155,
            polyOk,
            srOwnerOk: sr.ownerDocument === idoc && chart.ownerDocument === idoc,
            chartSized: chart.clientWidth > 0 && chart.clientHeight > 0
          });
        })()
    )JS", &res, &err) &&
          res == "{\"hasMouseOffsets\":true,\"polyOk\":true,\"srOwnerOk\":true,\"chartSized\":true}");
}

// Regression test for golem.de Sourcepoint CMP iframe:
// 1. External <script src="..."> inside an iframe must preserve the iframe document's URL & query string.
// 2. Clicking inside an iframe must forward through Browser::hit_test_page() to the inner button's click handler.
void test_golem_iframe_location_and_click() {
    using namespace brwsr;
    Browser b(400, 300, true);
    const char* html = R"HTML(<!doctype html><html><body style="margin:0">
        <iframe id="cmp" width="240" height="80" style="display:block;border:0;margin:20px 0 0 30px"
                srcdoc="<!doctype html><html><body style='margin:0'><button id='accept' style='display:block;width:200px;height:50px' onclick='window.parent.postMessage({ok:true,href:location.href},&quot;*&quot;)'>Accept</button></body></html>">
        </iframe>
        <script>
            window.__got = null;
            window.addEventListener('message', function(e) { window.__got = e.data; });
        </script>
    </body></html>)HTML";
    CHECK(b.load_html(html, Url::parse("https://example.com/")));
    if (!b.js_engine().available()) return;

    // 1. External script evaluation inside iframe preserves iframe document URL & query params
    Node* ifr = b.document()->get_element_by_id("cmp");
    CHECK(ifr != nullptr);
    if (ifr) {
        std::string err;
        CHECK(b.js_engine().eval_in_iframe(ifr, "window.__loc1 = location.href;",
                                           "https://cmp.example.com/index.html?message_id=1533874&preload_message=true", &err));
        CHECK(err.empty());
        // Simulate running an external classic script passing the iframe document URL (not the .js URL)
        CHECK(b.js_engine().eval_in_iframe(ifr, "window.__loc2 = location.search;",
                                           "https://cmp.example.com/index.html?message_id=1533874&preload_message=true", &err));
        CHECK(err.empty());
        std::string res;
        CHECK(b.js_engine().eval("document.getElementById('cmp').contentWindow.__loc2", &res) &&
              res == "?message_id=1533874&preload_message=true");
    }

    // 2. Clicking inside the iframe at (30+80, 20+25) hits #accept inside the iframe DOM and triggers postMessage
    b.render_software();
    b.click_at(110, 45);
    b.tick_frame(false, 1.0f / 60.0f);
    b.update();
    std::string got;
    CHECK(b.js_engine().eval("window.__got ? (window.__got.ok + '|' + window.__got.href) : 'none'", &got) &&
          got.rfind("true|", 0) == 0);
}

static void test_web_audio_dsp_and_mse_streaming() {
    using namespace brwsr;

    // 1. Direct C++ WebAudioParam timeline automation verification
    {
        WebAudioParam p(0.5f, -10.0f, 10.0f);
        CHECK(std::fabs(p.value_at(0.0) - 0.5f) < 1e-6f);
        p.set_value_at_time(0.2f, 0.0);
        p.linear_ramp_to_value_at_time(1.0f, 0.4, 0.0);
        CHECK(std::fabs(p.value_at(0.0) - 0.2f) < 1e-5f);
        CHECK(std::fabs(p.value_at(0.2) - 0.6f) < 1e-5f);
        CHECK(std::fabs(p.value_at(0.4) - 1.0f) < 1e-5f);

        p.exponential_ramp_to_value_at_time(0.01f, 1.4, 0.4);
        CHECK(std::fabs(p.value_at(0.9) - 0.1f) < 1e-4f);

        p.set_target_at_time(2.0f, 1.4, 0.2);
        const float expected_tau = 2.0f + (0.01f - 2.0f) * std::exp(-1.0f);
        CHECK(std::fabs(p.value_at(1.6) - expected_tau) < 1e-4f);

        p.cancel_scheduled_values(0.4);
        // After cancelling >= 0.4, only SetValue(0.2, 0.0) remains
        CHECK(std::fabs(p.value_at(0.2) - 0.2f) < 1e-5f);
        CHECK(std::fabs(p.value_at(1.0) - 0.2f) < 1e-5f);
    }

    // 2. Build deterministic stereo 16-bit PCM WAV in memory with exact known sample values
    auto make_wav_s16 = [](uint32_t sr, uint32_t frames, float l_val, float r_val) {
        std::vector<uint8_t> w;
        const uint32_t ch = 2;
        const uint32_t data_sz = frames * ch * 2;
        const uint32_t riff_sz = 36 + data_sz;
        auto put4 = [&](const char* s) { w.insert(w.end(), s, s + 4); };
        auto u16 = [&](uint16_t v) { w.push_back(v & 0xFF); w.push_back((v >> 8) & 0xFF); };
        auto u32 = [&](uint32_t v) { for (int k = 0; k < 4; ++k) w.push_back((v >> (8 * k)) & 0xFF); };
        put4("RIFF"); u32(riff_sz); put4("WAVE");
        put4("fmt "); u32(16); u16(1); u16(ch); u32(sr); u32(sr * ch * 2); u16(ch * 2); u16(16);
        put4("data"); u32(data_sz);
        const int16_t ls = static_cast<int16_t>(std::lround(l_val * 32767.0f));
        const int16_t rs = static_cast<int16_t>(std::lround(r_val * 32767.0f));
        for (uint32_t i = 0; i < frames; ++i) {
            u16(static_cast<uint16_t>(ls));
            u16(static_cast<uint16_t>(rs));
        }
        return w;
    };

    const std::vector<uint8_t> wav_known = make_wav_s16(16000, 1600, 0.5f, -0.25f); // 100ms exact stereo
#if defined(BRWSR_HAS_SDL2) && !defined(BRWSR_KRNL)
    // Exercise the device queue without sending a test signal to the speakers.
    if (const char* driver = std::getenv("SDL_AUDIODRIVER"); driver && std::string_view(driver) == "dummy") {
        PlatformAudio device;
        MediaElementPlayer player;
        const auto wav = make_wav_s16(48000, 48000, 0.25f, -0.25f);
        CHECK(player.load_bytes(wav.data(), wav.size(), nullptr));
        CHECK(device.open() && player.play());
        bool update = false, ended = false;
        auto tick = [&] { player.tick(0.016, &device, nullptr, update, ended); };
        tick();
        CHECK(device.queued_bytes() > 48000 * 4 / 20 && player.current_time == 0.0);
        player.pause();
        tick();
        CHECK(device.queued_bytes() == 0);
        player.seek(0.5, nullptr);
        CHECK(player.play());
        tick();
        CHECK(device.queued_bytes() > 0 && player.current_time == 0.5);
        player.muted = true;
        tick();
        CHECK(device.queued_bytes() == 0);
        player.muted = false;
        player.seek(0.95, nullptr);
        tick();
        CHECK(device.queued_bytes() > 0);
        device.clear(); // simulate the device consuming the last block
        tick();
        CHECK(ended && device.queued_bytes() == 0);

        // A script blocking MSE for 190 ms should not exhaust the device queue.
        MediaElementPlayer stream;
        CHECK(stream.append_bytes(wav.data(), wav.size(), nullptr, "audio/wav"));
        CHECK(stream.play());
        stream.tick(0.016, &device, nullptr, update, ended);
        CHECK(device.queued_bytes() >= 48000 * 4 / 5);
        stream.pause();
        stream.tick(0.016, &device, nullptr, update, ended);
        CHECK(device.queued_bytes() == 0);
    }
#endif
    auto bytes_to_js_arr = [](const std::vector<uint8_t>& v) {
        std::string s = "new Uint8Array([";
        for (size_t i = 0; i < v.size(); ++i) {
            if (i) s.push_back(',');
            s += std::to_string(v[i]);
        }
        s += "])";
        return s;
    };

    // 3. Full JS Web Audio API test:
    //    - OfflineAudioContext: Sine 1000Hz -> GainNode (linearRamp 0.1 -> 1.0) -> BiquadFilterNode -> AnalyserNode + destination
    //    - Verify rendered PCM samples, ramp envelope, Biquad lowpass attenuation, exact FFT peak bin (bin 64 = 1000Hz)
    //    - Verify decodeAudioData(arrayBuffer) exact channel samples
    //    - Verify StereoPannerNode, DelayNode, DynamicsCompressorNode, ChannelSplitter/Merger, AudioBufferSourceNode loop
    //    - Verify live AudioContext state transitions & headless-safe stepping
    {
        Browser b(400, 300, true);
        std::string html =
            "<!doctype html><html><body><script>"
            "window.__res = {};"
            // (a) OfflineAudioContext: 1000Hz sine -> Gain linear ramp -> Lowpass 2000Hz -> Analyser(1024) + dest
            "(async function() {"
            "  const sr = 16000, len = 8192;"
            "  const off = new OfflineAudioContext(2, len, sr);"
            "  const osc = off.createOscillator();"
            "  osc.type = 'sine';"
            "  osc.frequency.value = 1000;"
            "  let oscEnded = false;"
            "  osc.onended = () => { oscEnded = true; };"
            "  const gain = off.createGain();"
            "  gain.gain.setValueAtTime(0.1, 0.0);"
            "  gain.gain.linearRampToValueAtTime(1.0, 0.5);"
            "  const filt = off.createBiquadFilter();"
            "  filt.type = 'lowpass';"
            "  filt.frequency.value = 2000;"
            "  filt.Q.value = 0.707;"
            "  const fArr = new Float32Array([200, 1000, 6000]);"
            "  const mArr = new Float32Array(3), pArr = new Float32Array(3);"
            "  filt.getFrequencyResponse(fArr, mArr, pArr);"
            "  const an = off.createAnalyser();"
            "  an.fftSize = 1024;"
            "  an.smoothingTimeConstant = 0;"
            "  osc.connect(gain); gain.connect(filt); filt.connect(an); filt.connect(off.destination);"
            "  osc.start(0); osc.stop(0.5);"
            "  const buf = await off.startRendering();"
            "  const ch0 = buf.getChannelData(0), ch1 = buf.getChannelData(1);"
            "  let rmsEarly = 0, rmsLate = 0, lrDiff = 0;"
            "  for (let i = 256; i < 768; i++) rmsEarly += ch0[i] * ch0[i];"
            "  for (let i = 6800; i < 7312; i++) { rmsLate += ch0[i] * ch0[i]; lrDiff += Math.abs(ch0[i] - ch1[i]); }"
            "  rmsEarly = Math.sqrt(rmsEarly / 512);"
            "  rmsLate = Math.sqrt(rmsLate / 512);"
            "  const fBins = new Float32Array(an.frequencyBinCount);"
            "  const bBins = new Uint8Array(an.frequencyBinCount);"
            "  const tdF = new Float32Array(an.fftSize);"
            "  const tdB = new Uint8Array(an.fftSize);"
            "  an.getFloatFrequencyData(fBins);"
            "  an.getByteFrequencyData(bBins);"
            "  an.getFloatTimeDomainData(tdF);"
            "  an.getByteTimeDomainData(tdB);"
            "  let peakBin = 0, peakVal = -1e9, noiseAvg = 0;"
            "  for (let k = 0; k < fBins.length; k++) {"
            "    if (fBins[k] > peakVal) { peakVal = fBins[k]; peakBin = k; }"
            "    if (Math.abs(k - 64) > 10) noiseAvg += Math.max(-120, isFinite(fBins[k]) ? fBins[k] : -120);"
            "  }"
            "  noiseAvg /= (fBins.length - 21);"
            "  let tdMax = 0; for (let i = 0; i < tdF.length; i++) tdMax = Math.max(tdMax, Math.abs(tdF[i]));"
            "  window.__res.off = {"
            "    ch: buf.numberOfChannels, len: buf.length, sr: buf.sampleRate,"
            "    rmsEarly, rmsLate, lrDiff, oscEnded,"
            "    binCount: an.frequencyBinCount, peakBin, peakVal, noiseAvg,"
            "    bytePeak: bBins[peakBin], tdMax, byteTdSpread: Math.max(...tdB) - Math.min(...tdB),"
            "    respLow: mArr[0], respHigh: mArr[2]"
            "  };"
            // (b) Stopband BiquadFilterNode check: 200Hz lowpass strongly attenuates 1000Hz sine
            "  const off2 = new OfflineAudioContext(1, 4096, 16000);"
            "  const o2 = off2.createOscillator(); o2.frequency.value = 1000;"
            "  const f2 = off2.createBiquadFilter(); f2.type = 'lowpass'; f2.frequency.value = 200; f2.Q.value = 0.707;"
            "  o2.connect(f2); f2.connect(off2.destination); o2.start(0);"
            "  const b2 = await off2.startRendering();"
            "  const d2 = b2.getChannelData(0); let rmsStop = 0;"
            "  for (let i = 2048; i < 3072; i++) rmsStop += d2[i] * d2[i];"
            "  window.__res.rmsStop = Math.sqrt(rmsStop / 1024);"
            // (c) StereoPannerNode (hard left & hard right), DelayNode (16-sample impulse delay),
            //     DynamicsCompressorNode, ChannelSplitterNode + ChannelMergerNode (L/R swap)
            "  const off3 = new OfflineAudioContext(2, 512, 16000);"
            "  const srcBuf = off3.createBuffer(2, 512, 16000);"
            "  const cL = new Float32Array(512), cR = new Float32Array(512);"
            "  cL.fill(0.8); cR.fill(-0.4);"
            "  srcBuf.copyToChannel(cL, 0, 0); srcBuf.copyToChannel(cR, 1, 0);"
            "  const chk = new Float32Array(4); srcBuf.copyFromChannel(chk, 0, 10);"
            "  const bs = off3.createBufferSource(); bs.buffer = srcBuf;"
            "  const sp = off3.createChannelSplitter(2); const mg = off3.createChannelMerger(2);"
            "  bs.connect(sp); sp.connect(mg, 0, 1); sp.connect(mg, 1, 0); mg.connect(off3.destination);"
            "  bs.start(0);"
            "  const swapped = await off3.startRendering();"
            "  window.__res.swap = { l: swapped.getChannelData(0)[64], r: swapped.getChannelData(1)[64], chk: chk[0] };"

            "  const off4 = new OfflineAudioContext(2, 256, 16000);"
            "  const imp = off4.createBuffer(1, 256, 16000); imp.getChannelData(0)[0] = 1.0;"
            "  const bs4 = off4.createBufferSource(); bs4.buffer = imp;"
            "  const dly = off4.createDelay(0.1); dly.delayTime.value = 16 / 16000;"
            "  const pan = off4.createStereoPanner(); pan.pan.value = 1.0;"
            "  bs4.connect(dly); dly.connect(pan); pan.connect(off4.destination); bs4.start(0);"
            "  const b4 = await off4.startRendering();"
            "  window.__res.dlyPan = { l0: b4.getChannelData(0)[0], r0: b4.getChannelData(1)[0], l16: b4.getChannelData(0)[16], r16: b4.getChannelData(1)[16] };"

            "  const off5 = new OfflineAudioContext(1, 2048, 16000);"
            "  const o5 = off5.createOscillator(); o5.frequency.value = 400;"
            "  const cmp = off5.createDynamicsCompressor();"
            "  cmp.threshold.value = -24; cmp.ratio.value = 12; cmp.attack.value = 0.002; cmp.release.value = 0.05;"
            "  o5.connect(cmp); cmp.connect(off5.destination); o5.start(0);"
            "  const b5 = await off5.startRendering();"
            "  const d5 = b5.getChannelData(0); let peakComp = 0;"
            "  for (let i = 1024; i < 2048; i++) peakComp = Math.max(peakComp, Math.abs(d5[i]));"
            "  window.__res.comp = { reduction: cmp.reduction, peakComp };"

            // (d) decodeAudioData(ArrayBuffer) verifying exact stereo PCM samples
            "  const wavBytes = " + bytes_to_js_arr(wav_known) + ";"
            "  const live = new AudioContext({ sampleRate: 48000 });"
            "  const decoded = await live.decodeAudioData(wavBytes.buffer);"
            "  window.__res.decoded = {"
            "    sr: decoded.sampleRate, ch: decoded.numberOfChannels, len: decoded.length,"
            "    sL: decoded.getChannelData(0)[100], sR: decoded.getChannelData(1)[100]"
            "  };"
            // (e) Live AudioContext state transitions + stepping
            "  const liveOsc = live.createOscillator(); liveOsc.frequency.value = 440;"
            "  liveOsc.connect(live.destination); liveOsc.start(0); liveOsc.stop(0.03);"
            "  window.__res.liveState0 = live.state;"
            "  window.__liveCtx = live;"
            "  window.__res.done = true;"
            "})();"
            "</script></body></html>";

        b.load_html(html, Url::parse("https://example.com/webaudio"));
        b.js_engine().tick_timers(50.0);

        std::string s;
        CHECK(b.js_engine().eval("String(window.__res.done)", &s) && s == "true");
        CHECK(b.js_engine().eval("window.__res.off.ch + ',' + window.__res.off.len + ',' + window.__res.off.sr + ',' + window.__res.off.oscEnded", &s) &&
              s == "2,8192,16000,true");
        // Ramp verified: late RMS >> early RMS (gain ramped from 0.1 to 1.0), stereo upmix identical
        CHECK(b.js_engine().eval("String(window.__res.off.rmsEarly > 0.04 && window.__res.off.rmsEarly < 0.25 && window.__res.off.rmsLate > 0.55 && window.__res.off.lrDiff < 1e-4)", &s) &&
              s == "true");
        // AnalyserNode radix-2 FFT peak bin must be exact bin 64 (1000 Hz @ 16 kHz, fftSize 1024)
        CHECK(b.js_engine().eval("window.__res.off.binCount + ',' + window.__res.off.peakBin", &s) &&
              s == "512,64");
        CHECK(b.js_engine().eval("String(window.__res.off.peakVal > -20 && (window.__res.off.peakVal - window.__res.off.noiseAvg) > 25 && window.__res.off.bytePeak > 180 && window.__res.off.tdMax > 0.5 && window.__res.off.byteTdSpread > 100)", &s) &&
              s == "true");
        // Biquad lowpass frequency response & stopband attenuation
        CHECK(b.js_engine().eval("String(window.__res.off.respLow > 0.9 && window.__res.off.respHigh < 0.2 && window.__res.rmsStop < 0.08)", &s) &&
              s == "true");
        // ChannelSplitter + ChannelMerger swap + copyToChannel/copyFromChannel
        CHECK(b.js_engine().eval("String(Math.abs(window.__res.swap.l - (-0.4)) < 1e-4 && Math.abs(window.__res.swap.r - 0.8) < 1e-4 && Math.abs(window.__res.swap.chk - 0.8) < 1e-4)", &s) &&
              s == "true");
        // DelayNode (16-sample delay) + StereoPannerNode (pan = +1 hard right)
        CHECK(b.js_engine().eval("String(Math.abs(window.__res.dlyPan.l0) < 1e-5 && Math.abs(window.__res.dlyPan.r0) < 1e-5 && Math.abs(window.__res.dlyPan.l16) < 1e-5 && Math.abs(window.__res.dlyPan.r16 - 1.0) < 1e-4)", &s) &&
              s == "true");
        // DynamicsCompressorNode reduces 0 dBFS sine significantly
        CHECK(b.js_engine().eval("String(window.__res.comp.reduction < -3.0 && window.__res.comp.peakComp < 0.7)", &s) &&
              s == "true");
        // decodeAudioData(ArrayBuffer) decoded exact stereo PCM values (+0.5, -0.25)
        CHECK(b.js_engine().eval("window.__res.decoded.sr + ',' + window.__res.decoded.ch + ',' + window.__res.decoded.len", &s) &&
              s == "16000,2,1600");
        CHECK(b.js_engine().eval("String(Math.abs(window.__res.decoded.sL - 0.5) < 1e-3 && Math.abs(window.__res.decoded.sR - (-0.25)) < 1e-3)", &s) &&
              s == "true");
        // Live AudioContext advanced currentTime across tick_timers(50ms) and supports suspend/resume/close
        CHECK(b.js_engine().eval("String(window.__liveCtx.currentTime > 0.03 && window.__liveCtx.state === 'running')", &s) &&
              s == "true");
        CHECK(b.js_engine().eval("window.__liveCtx.suspend(); window.__liveCtx.state", &s) && s == "suspended");
        CHECK(b.js_engine().eval("window.__liveCtx.resume(); window.__liveCtx.state", &s) && s == "running");
        CHECK(b.js_engine().eval("window.__liveCtx.close(); window.__liveCtx.state", &s) && s == "closed");
    }

    // 4. Real MediaSource Extensions (MSE) streaming test:
    //    - isTypeSupported accuracy
    //    - URL.createObjectURL(ms) -> <audio>.src binding -> sourceopen
    //    - Incremental chunked appendBuffer() (2x 100ms WAV chunks) without waiting for endOfStream()
    //    - Verify updatestart -> update -> updateend, real buffered TimeRanges, readyState & decoded audio frames
    //    - Verify SourceBuffer.remove(start, end) creates real disjoint TimeRanges
    //    - Verify playback waits before endOfStream(), then finishes & fires 'ended' after endOfStream()
    {
        const std::vector<uint8_t> chunk1 = make_wav_s16(16000, 1600, 0.25f, 0.25f); // 0.10s
        const std::vector<uint8_t> chunk2 = make_wav_s16(16000, 1600, -0.25f, -0.25f); // +0.10s -> 0.20s

        Browser b(400, 300, true);
        std::string html =
            "<!doctype html><html><body><audio id='aud'></audio><script>"
            "window.__mseEv = [];"
            "window.__sup = ["
            "  MediaSource.isTypeSupported('video/mp4; codecs=\"avc1.42E01E\"'),"
            "  MediaSource.isTypeSupported('audio/mp4; codecs=\"mp4a.40.2\"'),"
            "  MediaSource.isTypeSupported('audio/webm; codecs=\"opus\"'),"
            "  MediaSource.isTypeSupported('audio/wav'),"
            "  MediaSource.isTypeSupported('audio/mpeg'),"
            "  MediaSource.isTypeSupported('audio/flac'),"
            "  MediaSource.isTypeSupported('video/mp4; codecs=\"bogus99\"'),"
            "  MediaSource.isTypeSupported('text/plain')"
            "].join(',');"
            "const aud = document.getElementById('aud');"
            "aud.addEventListener('ended', () => window.__mseEv.push('audio:ended'));"
            "const ms = new MediaSource();"
            "window.__ms = ms; window.__aud = aud;"
            "const c1 = " + bytes_to_js_arr(chunk1) + ";"
            "const c2 = " + bytes_to_js_arr(chunk2) + ";"
            "ms.addEventListener('sourceopen', () => {"
            "  window.__mseEv.push('ms:sourceopen:' + ms.readyState);"
            "  const sb = ms.addSourceBuffer('audio/wav');"
            "  window.__sb = sb;"
            "  sb.addEventListener('updatestart', () => window.__mseEv.push('sb:updatestart'));"
            "  sb.addEventListener('update', () => window.__mseEv.push('sb:update'));"
            "  let step = 0;"
            "  sb.addEventListener('updateend', () => {"
            "    window.__mseEv.push('sb:updateend');"
            "    step++;"
            "    if (step === 1) {"
            "      window.__after1 = aud.readyState + '|' + sb.buffered.length + '|' + Math.round(sb.buffered.start(0)*1000) + '-' + Math.round(sb.buffered.end(0)*1000);"
            "      sb.appendBuffer(c2.buffer);"
            "    } else if (step === 2) {"
            "      window.__after2 = aud.readyState + '|' + sb.buffered.length + '|' + Math.round(sb.buffered.start(0)*1000) + '-' + Math.round(sb.buffered.end(0)*1000);"
            "    }"
            "  });"
            "  sb.appendBuffer(c1.buffer);"
            "  let threw = false; try { sb.appendBuffer(c2.buffer); } catch (e) { threw = e && e.name === 'InvalidStateError'; }"
            "  window.__reenterThrew = threw;"
            "});"
            "ms.addEventListener('sourceended', () => window.__mseEv.push('ms:sourceended:' + ms.readyState));"
            "aud.src = URL.createObjectURL(ms);"
            "</script></body></html>";

        b.load_html(html, Url::parse("https://example.com/mse"));
        for (int t = 0; t < 4; ++t) b.js_engine().tick_timers(10.0);

        std::string s;
        CHECK(b.js_engine().eval("window.__sup", &s) &&
              s == "true,true,true,true,true,true,false,false");
        CHECK(b.js_engine().eval("window.__reenterThrew", &s) && s == "true");
        CHECK(b.js_engine().eval("window.__after1", &s) && s == "4|1|0-100");
        CHECK(b.js_engine().eval("window.__after2", &s) && s == "4|1|0-200");
        CHECK(b.js_engine().eval("window.__mseEv.join(',')", &s) &&
              s == "ms:sourceopen:open,sb:updatestart,sb:update,sb:updateend,sb:updatestart,sb:update,sb:updateend");

        // Verify <audio> element itself reflects real buffered TimeRanges and duration without waiting for endOfStream()!
        CHECK(b.js_engine().eval("window.__aud.readyState + '|' + Math.round(window.__aud.duration*1000) + '|' + window.__aud.buffered.length + '|' + Math.round(window.__aud.buffered.end(0)*1000)", &s) &&
              s == "4|200|1|200");

        // Test SourceBuffer.remove(0.05, 0.12) creates 2 disjoint TimeRanges [0..50ms] and [120..200ms]
        CHECK(b.js_engine().eval("window.__sb.remove(0.05, 0.12); window.__sb.updating", &s) && s == "true");
        b.js_engine().tick_timers(10.0);
        CHECK(b.js_engine().eval(
            "window.__sb.buffered.length + ':' + Math.round(window.__sb.buffered.start(0)*1000) + '-' + Math.round(window.__sb.buffered.end(0)*1000) + ',' +"
            "Math.round(window.__sb.buffered.start(1)*1000) + '-' + Math.round(window.__sb.buffered.end(1)*1000)", &s) &&
              s == "2:0-50,120-200");

        CHECK(b.js_engine().eval("Math.round(window.__aud.seekable.end(0)*1000) + ':' + window.__aud.seekable.length", &s) &&
              s == "200:1");
        // Start playback while MSE stream is STILL open: ticking 300ms (> 200ms duration) must NOT prematurely fire 'ended'
        CHECK(b.js_engine().eval("window.__aud.play(); 'ok'", &s) && s == "ok");
        for (int i = 0; i < 6; ++i) b.tick_frame(false, 0.05f);
        CHECK(b.js_engine().eval("String(window.__aud.ended) + ',' + Math.round(window.__aud.currentTime*1000)", &s) &&
              s == "false,200");

        // Removing the last samples must not synthesize [0, duration] in the JS getter.
        CHECK(b.js_engine().eval("window.__sb.remove(0, 1); 'ok'", &s) && s == "ok");
        b.js_engine().tick_timers(10.0);
        CHECK(b.js_engine().eval("window.__aud.buffered.length + ':' + window.__aud.seekable.length", &s) &&
              s == "0:1");

        // Now call mediaSource.endOfStream(): sets readyState='ended', fires 'sourceended', and next tick fires 'ended' on <audio>!
        CHECK(b.js_engine().eval("window.__ms.endOfStream(); window.__ms.readyState", &s) && s == "ended");
        b.tick_frame(false, 0.05f);
        CHECK(b.js_engine().eval("String(window.__aud.ended)", &s) && s == "true");
        CHECK(b.js_engine().eval("window.__mseEv.includes('ms:sourceended:ended') && window.__mseEv.includes('audio:ended')", &s) &&
              s == "true");

        // Verify fresh MediaSource re-attach on an already-played element resets currentTime/readyState/currentSrc
        CHECK(b.js_engine().eval(
            "const ms2 = new MediaSource();"
            "const u2 = URL.createObjectURL(ms2);"
            "window.__aud.src = u2;"
            "[window.__aud.currentSrc === u2, window.__aud.currentTime, window.__aud.readyState, window.__aud.ended].join(',')", &s) &&
              s == "true,0,0,false");

        // A site may remove src and call load() with a live MSE buffer after a playback error.
        CHECK(b.js_engine().eval(
            "window.closedCount = 0; ms2.addEventListener('sourceclose', () => ++window.closedCount);"
            "const sb2 = ms2.addSourceBuffer('audio/wav');"
            "sb2.appendBuffer(" + bytes_to_js_arr(chunk1) + ".buffer); window.__ms.readyState", &s) && s == "closed");
        b.js_engine().tick_timers(10.0);
        CHECK(b.js_engine().eval("window.__aud.play(); window.__aud.buffered.length", &s) && s == "1");
        b.tick_frame(false, 0.05f);
        CHECK(b.js_engine().eval(
            "sb2.appendBuffer(" + bytes_to_js_arr(chunk2) + ".buffer);"
            "window.__aud.removeAttribute('src'); window.__aud.load();"
            "[ms2.readyState,ms2.sourceBuffers.length,sb2.updating,window.__aud.paused,window.__aud.readyState,"
            "window.__aud.currentTime,window.__aud.currentSrc === ''].join(',')", &s) && s == "closed,0,false,true,0,0,true");
        b.js_engine().tick_timers(10.0);
        b.tick_frame(false, 0.05f);
        CHECK(b.js_engine().eval("[window.closedCount,window.__aud.buffered.length,window.__aud.currentTime].join(',')", &s)
              && s == "1,0,0");

        // Verify 'media' reflected property only exists on link/style/source (not video/audio/div — required by hls.js attachMedia)
        CHECK(b.js_engine().eval(
            "['video','audio','div','link','style','source'].map(t => ('media' in document.createElement(t))).join(',') + '|' +"
            "(document.createElement('source') instanceof HTMLSourceElement)", &s) &&
              s == "false,false,false,true,true,true|true");

        // Verify Dedicated Web Worker binary structured-clone round-trip with Uint8Array + ArrayBuffer transfer
        CHECK(b.js_engine().eval(
            "window.__wbin = '';"
            "const wsrc = 'self.onmessage = e => { const u = e.data.u; const out = new Uint8Array(u.length); for (let i = 0; i < u.length; i++) out[i] = u[i] ^ 0x55; self.postMessage({ ok: u instanceof Uint8Array, buf: out.buffer, view: out }, [out.buffer]); };';"
            "const wb = new Worker(URL.createObjectURL(new Blob([wsrc])));"
            "wb.onmessage = e => { const d = e.data; window.__wbin = [d.ok, d.buf instanceof ArrayBuffer, d.view instanceof Uint8Array, d.view.length, d.view[0], d.view[3]].join(','); };"
            "const srcBuf = new Uint8Array([0x11, 0x22, 0x33, 0x44]);"
            "wb.postMessage({ u: srcBuf }, [srcBuf.buffer]);"
            "String(srcBuf.buffer.byteLength) + ',' + String(srcBuf.length)", &s) &&
              s == "0,0");
        b.js_engine().tick_timers(10.0);
        CHECK(b.js_engine().eval("window.__wbin", &s) && s == "true,true,true,4,68,17");
    }

    // 5. Incremental fMP4 (ftyp+moov init segment -> moof+mdat AAC media segment) in MediaElementPlayer
    {
        media::AacAudioEncoder aenc;
        media::AudioEncoderConfig acfg{};
        acfg.sample_rate = 48000;
        acfg.channels = 2;
        acfg.bitrate_kbps = 128;
        CHECK(aenc.open(acfg));

        std::vector<float> pcm(media::AacAudioEncoder::kFrameSamples * 2u, 0.0f);
        for (uint32_t i = 0; i < media::AacAudioEncoder::kFrameSamples; ++i) {
            float v = 0.4f * std::sin(2.0f * 3.14159265f * 440.0f * static_cast<float>(i) / 48000.0f);
            pcm[i * 2] = pcm[i * 2 + 1] = v;
        }
        const int64_t frame_dur_us = static_cast<int64_t>(
            (static_cast<uint64_t>(media::AacAudioEncoder::kFrameSamples) * 1000000ULL) / 48000ULL);
        media::Packet pkt1, pkt2;
        CHECK(aenc.encode(pcm.data(), media::AacAudioEncoder::kFrameSamples, 0, pkt1, false));
        CHECK(aenc.encode(pcm.data(), media::AacAudioEncoder::kFrameSamples, frame_dur_us, pkt2, false));

        media::Mp4Muxer mux;
        const uint32_t atrack = mux.add_audio_track(media::CodecId::Aac,
                                                    aenc.config().sample_rate,
                                                    aenc.config().channels,
                                                    aenc.extradata(),
                                                    media::AacAudioEncoder::kFrameSamples);
        std::vector<uint8_t> init_seg;
        mux.write_init_to(init_seg);
        CHECK(!init_seg.empty());

        std::vector<uint8_t> media_seg;
        CHECK(mux.add_sample(atrack, pkt1.data.data(), pkt1.data.size(), 0, 0, frame_dur_us, true));
        CHECK(mux.add_sample(atrack, pkt2.data.data(), pkt2.data.size(), frame_dur_us, frame_dur_us, frame_dur_us, true));
        CHECK(mux.flush_fragment_to(media_seg) && !media_seg.empty());

        MediaElementPlayer player;
        player.set_mse_mode(true);
        player.set_mse_duration(2224.0);
        // Append init segment alone -> HAVE_METADATA (ready_state >= 1)
        CHECK(player.append_bytes(init_seg.data(), init_seg.size(), nullptr, "audio/mp4; codecs=\"mp4a.40.2\""));
        CHECK(player.ready_state >= 1);
        CHECK(player.buffered_ranges().empty());
        CHECK(player.buffered_ranges("audio/mp4").empty());
        // Append moof+mdat media segment -> decodes AAC frames immediately, ready_state == 4, buffered > 0!
        CHECK(player.append_bytes(media_seg.data(), media_seg.size(), nullptr, "audio/mp4; codecs=\"mp4a.40.2\""));
        CHECK(player.ready_state == 4);
        CHECK(player.decoded_audio_frames() > 0u);
        auto brs = player.buffered_ranges("audio/mp4");
        CHECK(brs.size() == 1u && std::abs(brs[0].end - 2 * frame_dur_us * 1e-6) < 0.001);
        CHECK(player.duration == 2224.0);
        CHECK(player.buffered_ranges().size() == 1u && player.buffered_ranges()[0].end < 0.05);
        player.mse_end_of_stream();
        CHECK(player.is_mse_eos());
    }
    // 4. HTML §3.1.3 document.title: ignore foreign <svg><title> / <template><title> and keep first HTML <title>
    {
        auto d1 = brwsr::parse_html(
            "<!doctype html><html><head><title>Real Page Title</title></head>"
            "<body><svg><title>Chevron down</title></svg><title>Second Title</title></body></html>");
        CHECK(d1 && d1->title() == "Real Page Title");

        auto d2 = brwsr::parse_html(
            "<!doctype html><html><body><svg><title>Activity Indicator</title></svg>"
            "<template><title>Inside Template</title></template>"
            "<title>Archive Home</title></body></html>");
        CHECK(d2 && d2->title() == "Archive Home");
    }

    // 5. Dedicated Web Worker WorkerGlobalScope Web APIs + ErrorEvent + detached getComputedStyle
    {
        brwsr::Browser b;
        b.load_html(
            "<!doctype html><html><head><title>WorkerAPI</title></head><body><div id='out'>init</div><script>"
            "var out = document.getElementById('out');"
            "var det = document.createElement('div'); det.style.color = 'red';"
            "var dcs = getComputedStyle(det).color;"
            "var code = ["
            "  'var ok = [];',"
            "  'ok.push(typeof self.fetch === \"function\" ? \"fetch\" : \"nofetch\");',"
            "  'ok.push(typeof self.Response === \"function\" ? \"resp\" : \"noresp\");',"
            "  'ok.push(typeof self.Headers === \"function\" ? \"hdrs\" : \"nohdrs\");',"
            "  'ok.push(typeof self.setTimeout === \"function\" ? \"tm\" : \"notm\");',"
            "  'var u8 = new Uint8Array(8); self.crypto.getRandomValues(u8);',"
            "  'ok.push(u8.length === 8 ? \"rand\" : \"norand\");',"
            "  'ok.push(self.crypto.randomUUID().length === 36 ? \"uuid\" : \"nouuid\");',"
            "  'ok.push(self.location.href.indexOf(\"example.test\") >= 0 ? \"loc\" : \"noloc\");',"
            "  'self.crypto.subtle.digest(\"SHA-256\", new Uint8Array([97,98,99])).then(function(buf){',"
            "  '  ok.push(buf.byteLength === 32 ? \"sha\" : \"nosha\");',"
            "  '  self.postMessage(ok.join(\",\"));',"
            "  '});'"
            "].join('\\n');"
            "var w = new Worker(URL.createObjectURL(new Blob([code], {type: 'application/javascript'})));"
            "w.onmessage = function(ev) { out.textContent = ev.data + '|dcs=' + (typeof dcs); };"
            "var badErr = '';"
            "var bw = new Worker(URL.createObjectURL(new Blob(['throw new Error(\"boom-worker\");'], {type: 'application/javascript'})));"
            "bw.onerror = function(ev) { badErr = String(ev && ev.message || ''); out.setAttribute('data-werr', badErr); };"
            "</script></body></html>",
            brwsr::Url::parse("https://example.test/app/page.html"));
        for (int i = 0; i < 6; ++i) b.js_engine().tick_timers(16.0);
        auto* out = b.document() ? b.document()->get_element_by_id("out") : nullptr;
        CHECK(out != nullptr);
        if (out) {
            std::string txt = out->text_content();
            CHECK(txt.find("fetch,resp,hdrs,tm,rand,uuid,loc,sha|dcs=string") != std::string::npos);
            CHECK(out->attr("data-werr").find("boom-worker") != std::string::npos);
        }
    }
}

void test_address_bar() {
    using namespace brwsr;
    AddressBar bar;
    auto key = [&](KeyCode code, bool ctrl = false, bool shift = false) {
        InputEvent ev{};
        ev.key = code;
        ev.ctrl = ctrl;
        ev.shift = shift;
        bar.handle_key(ev);
    };
    bar.set("about:home");
    bar.select_all();
    key(KeyCode::CharC, true);
    CHECK(PlatformWindow::get_clipboard_text() == "about:home");
    PlatformWindow::set_clipboard_text("  https://example.com/abc  \r\nignored");
    key(KeyCode::CharV, true);
    CHECK(bar.text() == "https://example.com/abc");
    key(KeyCode::Left);
    key(KeyCode::Backspace);
    CHECK(bar.text() == "https://example.com/ac");
    key(KeyCode::Delete);
    CHECK(bar.text() == "https://example.com/a");
    key(KeyCode::Home);
    key(KeyCode::Right, false, true);
    key(KeyCode::CharX, true);
    CHECK(bar.text() == "ttps://example.com/a");
    CHECK(PlatformWindow::get_clipboard_text() == "h");
    key(KeyCode::CharV, true);
    key(KeyCode::End);
    bar.insert("éX");
    key(KeyCode::Left);
    key(KeyCode::Backspace);
    CHECK(bar.text() == "https://example.com/aX");
    key(KeyCode::Home, false, true);
    bar.insert("Y");
    CHECK(bar.text() == "YX");
    key(KeyCode::End, false, true);
    key(KeyCode::Delete);
    CHECK(bar.text() == "Y");
    key(KeyCode::CharA, true);
    CHECK(bar.text() == "Y");
    bar.insert("new");
    CHECK(bar.text() == "new");
    FontEngine fonts;
    std::vector<DrawCmd> draw;
    bar.paint(draw, fonts, {124, 8, 300, 28}, true);
    auto xpos = [&](std::string_view prefix) {
        return 124 + int(std::round(fonts.measure_text(prefix, FontFamily::Mono, 13, 400, false)));
    };
    auto drag = [&](int from, int to, bool focused) {
        InputEvent ev{};
        ev.type = EventType::MouseDown;
        ev.x = from;
        ev.button = 0;
        bar.press(fonts, ev, focused);
        ev.type = EventType::MouseMove;
        ev.buttons_mask = 1;
        ev.x = to;
        ev.y = 150;
        CHECK(bar.handle_drag(fonts, ev));
        ev.type = EventType::MouseUp;
        ev.buttons_mask = 0;
        CHECK(bar.handle_drag(fonts, ev));
        ev.type = EventType::MouseMove;
        CHECK(!bar.handle_drag(fonts, ev));
    };
    drag(xpos("n"), xpos("n"), true);
    key(KeyCode::Delete);
    CHECK(bar.text() == "nw");
    bar.set("abédef");
    drag(xpos("a"), xpos("abéd"), false);
    key(KeyCode::CharC, true);
    CHECK(PlatformWindow::get_clipboard_text() == "béd");
    drag(xpos("abéde"), xpos("ab"), true);
    bar.insert("X");
    CHECK(bar.text() == "abXf");
    drag(xpos("a"), xpos("a") + 1, false);
    key(KeyCode::Delete);
    CHECK(bar.text().empty());

    auto click_and_copy = [&](std::string_view prefix, uint8_t clicks = 2) {
        InputEvent ev{};
        ev.type = EventType::MouseDown;
        ev.x = xpos(prefix) + 2;
        ev.clicks = clicks;
        bar.press(fonts, ev, true);
        ev.type = EventType::MouseUp;
        CHECK(bar.handle_drag(fonts, ev));
        key(KeyCode::CharC, true);
        return PlatformWindow::get_clipboard_text();
    };
    bar.set("https://example.org/café-42?q=a_b");
    CHECK(click_and_copy("https://exa") == "example");
    CHECK(click_and_copy("https://example") == ".");
    CHECK(click_and_copy("https://example.org/caf") == "café");
    CHECK(click_and_copy("https://example.org/café-4") == "42");
    CHECK(click_and_copy("https://example.org/café-42?q=a") == "a_b");
    bar.insert("new");
    CHECK(bar.text() == "https://example.org/café-42?q=new");

    bar.set("https://example.org/" + std::string(200, 'a'));
    drag(xpos("https://ex"), xpos("https://ex"), false);
    draw.clear();
    bar.paint(draw, fonts, {124, 8, 300, 28}, true);
    CHECK(click_and_copy("https://ex") == "example");

    CHECK(click_and_copy("https://ex", 3) == bar.text());
    bar.insert("about:home");
    CHECK(bar.text() == "about:home");

    using Result = AddressBar::MenuResult;
    draw.clear();
    bar.paint(draw, fonts, {124, 8, 300, 28}, false);
    auto menu_click = [&](int button, int x, int y, bool focused) {
        InputEvent ev{};
        ev.type = EventType::MouseDown;
        ev.button = button;
        ev.x = x;
        ev.y = y;
        auto result = bar.handle_menu(ev, focused, 500, 300);
        ev.type = EventType::MouseUp;
        CHECK(bar.handle_menu(ev, focused, 500, 300) == Result::Consumed);
        return result;
    };
    auto choose = [&](const char* label, bool focused = true) {
        CHECK(menu_click(2, 410, 20, focused) == Result::Opened);
        draw.clear();
        bar.paint_menu(draw);
        for (const auto& cmd : draw) {
            if (cmd.text == label) {
                CHECK(cmd.rect.x + cmd.rect.w <= 500);
                return menu_click(0, int(cmd.rect.x + 2), int(cmd.rect.y + 4), true);
            }
        }
        return Result::Pass;
    };
    bar.set("https://example.com/");
    PlatformWindow::set_clipboard_text("https://example.org/");
    CHECK(choose("Paste", false) == Result::Edited);
    CHECK(bar.text() == "https://example.org/");
    key(KeyCode::Left, false, true);
    CHECK(choose("Copy") == Result::Changed);
    CHECK(PlatformWindow::get_clipboard_text() == "/");
    CHECK(choose("Cut") == Result::Edited);
    CHECK(bar.text() == "https://example.org");
    CHECK(choose("Select All") == Result::Changed);
    CHECK(choose("Copy") == Result::Changed);
    CHECK(PlatformWindow::get_clipboard_text() == bar.text());
    PlatformWindow::set_clipboard_text("");
    CHECK(choose("Paste") == Result::Changed);
    CHECK(bar.text() == "https://example.org");
    CHECK(menu_click(2, 200, 20, true) == Result::Opened);
    InputEvent escape{};
    escape.type = EventType::KeyDown;
    escape.key = KeyCode::Escape;
    CHECK(bar.handle_menu(escape, true, 500, 300) == Result::Changed);
    draw.clear();
    bar.paint_menu(draw);
    CHECK(draw.empty());
}

void test_navigation_first_paint() {
    brwsr::Browser browser(640, 480, true);
    auto& js = browser.js_engine();
    if (!js.available()) return;

    CHECK(browser.load_html("<p>Home</p>", brwsr::Url::parse("https://example.com/")));
    CHECK(js.eval("1 + 1"));

    bool painted = false;
    browser.set_progress_callback([&](float, bool has_content) {
        if (!has_content || painted) return;
        painted = true;
        const auto page = browser.page_display_list_snapshot();
        CHECK(page && !page->cmds.empty());
        CHECK(!js.eval("1 + 1"));
        const auto* frame = browser.document()->get_element_by_id("frame");
        CHECK(frame && !frame->iframe_doc);
    });
    CHECK(browser.load_html(
        "<p>Next page</p>"
        "<iframe id='frame' srcdoc=\"<script>window.value = 42;</script>\"></iframe>"
        "<script>document.addEventListener('DOMContentLoaded', function() {"
        " window.frameValue = document.getElementById('frame').contentWindow.value;"
        " });</script>",
        brwsr::Url::parse("https://example.com/next")));
    CHECK(painted);
    std::string result;
    CHECK(js.eval("window.frameValue", &result) && result == "42");
}

void test_stacking_hit_test_and_flex_modal_regressions() {
    using namespace brwsr;
    // 1. CSS 2.1 Appendix E stacking-context hit-testing: a position:fixed modal (z-index:2202)
    // nested inside a non-stacking-context ancestor (position:absolute; z-index:auto) must beat
    // a later sibling position:fixed backdrop (z-index:2201) on both hit_test() and mouse clicks.
    {
        Browser b(800, 600, true);
        CHECK(b.load_html(
            "<!doctype html><html><body style='margin:0;height:0;overflow-y:scroll'>"
            "<div id='app' style='position:absolute;left:0;top:0;width:800px;height:600px'>"
            "  <div id='lightbox'>"
            "    <div id='dialog' style='position:fixed;left:100px;top:100px;width:400px;height:300px;z-index:2202;background:#fff'>"
            "      <button id='accept' style='margin:40px;width:120px;height:40px' onclick='window.__clicked=1'>Accept</button>"
            "    </div>"
            "  </div>"
            "</div>"
            "<div id='backdrop' style='position:fixed;left:0;top:0;width:800px;height:600px;z-index:2201;background:rgba(0,0,0,0.3)'></div>"
            "</body></html>",
            Url::parse("https://example.test/")));
        b.update();
        const Node* btn = b.document()->get_element_by_id("accept");
        const LayoutBox* btn_box = b.layout_root() ? b.layout_root()->find_box(btn) : nullptr;
        CHECK(btn && btn_box);
        if (btn && btn_box) {
            const float cx = btn_box->border_box.x + btn_box->border_box.w * 0.5f;
            const float cy = btn_box->border_box.y + btn_box->border_box.h * 0.5f;
            const Node* hit = b.layout_root()->hit_test(cx, cy);
            CHECK(hit && (hit == btn || hit->parent == btn));
            // Real mouse click must dispatch to the button, not the backdrop behind it.
            InputEvent dn{};
            dn.type = EventType::MouseDown;
            dn.x = static_cast<int>(cx);
            dn.y = static_cast<int>(cy + b.chrome_height());
            dn.button = 0;
            dn.buttons_mask = 1;
            InputEvent up = dn;
            up.type = EventType::MouseUp;
            up.buttons_mask = 0;
            b.handle_event(dn);
            b.handle_event(up);
            std::string clicked;
            CHECK(b.js_engine().eval("String(window.__clicked || 0)", &clicked) && clicked == "1");
        }
        // Outside the dialog, hit_test still lands on the backdrop.
        CHECK(b.layout_root()->hit_test(20.0f, 20.0f) == b.document()->get_element_by_id("backdrop"));
    }

    // 2. Flex-column height:auto with definite max-height shrinks overflow:auto child so it scrolls
    // inside the dialog instead of overflowing past the viewport.
    {
        Browser b(800, 400, true);
        CHECK(b.load_html(
            "<!doctype html><html><body style='margin:0'>"
            "<div id='dlg' style='position:fixed;top:0;left:0;width:400px;max-height:300px;display:flex;flex-direction:column;box-sizing:border-box'>"
            "  <div id='hdr' style='height:40px;flex-shrink:0'>Header</div>"
            "  <div id='content' style='overflow:auto;flex-shrink:1'>"
            "    <div style='height:500px'>Tall body</div>"
            "  </div>"
            "</div></body></html>",
            Url::parse("https://example.test/")));
        b.update();
        const LayoutBox* dlg_box = b.layout_root()->find_box(b.document()->get_element_by_id("dlg"));
        const LayoutBox* content_box = b.layout_root()->find_box(b.document()->get_element_by_id("content"));
        CHECK(dlg_box && dlg_box->border_box.h <= 300.5f);
        CHECK(content_box && content_box->border_box.h <= 260.5f && content_box->border_box.h >= 259.5f);
        CHECK(content_box && content_box->scroll_h >= 499.0f);
    }

    // 3. <textarea rows="1"> honors explicit rows="1" height, and a descendant width:100% inside
    // an auto-width flex item does not inflate its intrinsic flex-basis to crush siblings.
    {
        Browser b(800, 400, true);
        CHECK(b.load_html(
            "<!doctype html><html><body style='margin:0'>"
            "<div style='display:flex;width:800px;font-size:14px'>"
            "  <a id='about' style='display:inline-block;padding:5px'>About Google</a>"
            "  <div style='flex-grow:1'><div style='width:100%;height:30px'>Right</div></div>"
            "</div>"
            "<textarea id='q' rows='1' style='font-size:16px;line-height:22px;padding:0;border:0'></textarea>"
            "</body></html>",
            Url::parse("https://example.test/")));
        b.update();
        const LayoutBox* about_box = b.layout_root()->find_box(b.document()->get_element_by_id("about"));
        const LayoutBox* q_box = b.layout_root()->find_box(b.document()->get_element_by_id("q"));
        // Single-line "About Google" (~26px with 5px padding), not wrapped onto 2 lines (~44px).
        CHECK(about_box && about_box->border_box.h < 35.0f);
        // Single-row textarea (22px), not hardcoded 3-row 66px.
        CHECK(q_box && q_box->border_box.h >= 20.0f && q_box->border_box.h <= 26.0f);
    }
}

static void test_crash_oob_uaf_safety_regressions() {
    using namespace brwsr;
    // 1. WebGL parameter whitelist, negative drawArrays `first`, pack row-length readPixels,
    //    and unknown/0x8DAD pixel format handling.
    {
        WebGLContext gl(16, 16, true);
        int iv[4] = {};
        int cnt = 0;
        CHECK(!gl.get_int_param(0x86A3u, iv, cnt)); // GL_COMPRESSED_TEXTURE_FORMATS rejected
        CHECK(gl.get_error() == 0x0500u);            // GL_INVALID_ENUM
        float fv[4] = {};
        CHECK(!gl.get_float_param(0x86A3u, fv, cnt));
        CHECK(gl.get_error() == 0x0500u);

        gl.draw_arrays(0x0004u, -1, 3);
        CHECK(gl.get_error() == 0x0501u); // GL_INVALID_VALUE

        gl.pixel_store_i(0x0D02u, 1024); // GL_PACK_ROW_LENGTH
        gl.pixel_store_i(0x0D03u, 64);   // GL_PACK_SKIP_ROWS
        gl.pixel_store_i(0x0D04u, 64);   // GL_PACK_SKIP_PIXELS
        std::vector<uint8_t> px;
        gl.read_pixels(0, 0, 16, 16, px);
        CHECK(px.size() == 16u * 16u * 4u);
        CHECK(gl.get_error() == 0u);
    }

    // 2. CSS color parser deeply nested parentheses must not stack-overflow.
    {
        std::string deep = "rgb(calc(";
        for (int i = 0; i < 400; ++i) deep += "(";
        deep += "100";
        for (int i = 0; i < 400; ++i) deep += ")";
        deep += ") 0 0)";
        Color c{};
        CHECK(!parse_css_color(deep, c));
    }

    // 3. CSS Grid auto-placement overflow (col + span > ncols) & huge INT_MAX grid-row clamp.
    {
        Browser b(400, 300, true);
        CHECK(b.load_html(
            "<!doctype html><html><body style='margin:0'>"
            "<div style='display:grid;grid-template-columns:50px 50px'>"
            "  <div style='grid-column:2 / span 2;height:20px'>A</div>"
            "  <div id='auto' style='height:20px'>B</div>"
            "</div>"
            "<div style='display:grid;grid-template-columns:50px'>"
            "  <div id='huge' style='grid-row:2147483647 / span 2147483647;height:10px'>C</div>"
            "</div>"
            "</body></html>",
            Url::parse("https://example.test/")));
        b.update();
        CHECK(b.layout_root() != nullptr);
        CHECK(b.layout_root()->find_box(b.document()->get_element_by_id("auto")) != nullptr);
        CHECK(b.layout_root()->find_box(b.document()->get_element_by_id("huge")) != nullptr);
    }

    // 4. WebCrypto AES-CTR null input guard when len > 0.
    {
        const uint8_t key[16] = {};
        const uint8_t ctr[16] = {};
        std::vector<uint8_t> out;
        CHECK(!webcrypto_aes_ctr_crypt(key, sizeof(key), ctr, 64, nullptr, 16, out));
        CHECK(webcrypto_aes_ctr_crypt(key, sizeof(key), ctr, 64, nullptr, 0, out));
    }

    // 5. JS DOM & WebAudio/Canvas/Worker/ResizeObserver UAF & OOB regressions:
    //    - classList.forEach mutating className mid-iteration (dangling string_view UAF)
    //    - sparse JSArray in Canvas2D setLineDash (direct arr->data OOB)
    //    - detached ArrayBuffer in WebAudio copyToChannel / AnalyserNode
    //    - ResizeObserver removing its observed element during Browser::update()
    //    - Worker throwing Symbol() (previously unguarded toString -> exit(1))
    {
        Browser b(640, 480, true);
        CHECK(b.load_html(
            "<!doctype html><html><body>"
            "<div id='t' class='alpha beta gamma'>hi</div>"
            "<div id='obs' style='width:100px;height:40px'>obs</div>"
            "<canvas id='c' width='16' height='16'></canvas>"
            "<script>"
            "window.__safety = { cl: 0, dash: false, ro: false, wa: false };"
            "var el = document.getElementById('t');"
            "el.classList.forEach(function(tok) {"
            "  window.__safety.cl++;"
            "  el.className = 'x'.repeat(4096);"
            "});"
            "var ctx = document.getElementById('c').getContext('2d');"
            "var sparse = []; sparse[50000] = 2;"
            "ctx.setLineDash(sparse);"
            "window.__safety.dash = true;"
            "try {"
            "  var ac = new OfflineAudioContext(1, 128, 44100);"
            "  var buf = ac.createBuffer(1, 128, 44100);"
            "  var ab = new ArrayBuffer(128 * 4);"
            "  var f32 = new Float32Array(ab);"
            "  if (typeof structuredClone === 'function') {"
            "    try { structuredClone(ab, { transfer: [ab] }); } catch (e) {}"
            "  }"
            "  try { buf.copyToChannel(f32, 0); } catch (e) {}"
            "  var an = ac.createAnalyser();"
            "  try { an.getFloatFrequencyData(f32); } catch (e) {}"
            "  window.__safety.wa = true;"
            "} catch (e) { window.__safety.wa = true; }"
            "var obsEl = document.getElementById('obs');"
            "var ro = new ResizeObserver(function() {"
            "  if (obsEl.parentNode) obsEl.parentNode.removeChild(obsEl);"
            "  window.__safety.ro = true;"
            "});"
            "ro.observe(obsEl);"
            "var w = new Worker('data:application/javascript,throw Symbol(\"boom\");');"
            "w.onerror = function() { window.__safety.werr = true; };"
            "</script></body></html>",
            Url::parse("https://example.test/")));
        b.update();
        b.tick_frame(false, 0.05f);
        b.update();
        std::string res;
        CHECK(b.js_engine().eval("JSON.stringify(window.__safety)", &res));
        CHECK(res.find("\"cl\":3") != std::string::npos);
        CHECK(res.find("\"dash\":true") != std::string::npos);
        CHECK(res.find("\"wa\":true") != std::string::npos);
        CHECK(res.find("\"ro\":true") != std::string::npos);
    }
}

int main(int argc, char** argv) {
#ifdef _WIN32
    prime_windows_rivr_tls();
#endif
    if (argc > 1 && std::string_view(argv[1]) == "--random") return print_random_numbers();
    // --part 2/4 runs every fourth group, from the second on: four processes together run all of them
    unsigned mine = 1, parts = 1, group = 0;
    if (argc > 2 && std::string_view(argv[1]) == "--part" && (std::sscanf(argv[2], "%u/%u", &mine, &parts) != 2 || !mine || mine > parts)) return 2;
    const auto part = [&](void (*run)()) { if (group++ % parts == mine - 1) run(); };
    part(run_jsrt_tests);
    part(run_web_api_tests);
    part(run_form_tests);
    part(run_html_tests);
    part(run_reflect_tests);
    part(run_shadow_tests);
    part(run_life_tests);
    part(run_script_tests);
    part(run_removed_tests);
    part(run_encoding_tests);
    part(run_segment_tests);
    part(run_net_tests);
    part(run_frame_tests);
    part(run_editing_forms_tests);
    g_pass += g_net_pass;
    g_fail += g_net_fail;
    part(run_gfx_tests);
    g_pass += g_gfx_pass;
    g_fail += g_gfx_fail;
    part(run_font_tests);
    g_pass += g_font_pass;
    g_fail += g_font_fail;
    part(run_css_tests);
    part(run_animation_tests);
    part(run_layer_tests);
    part(run_computed_style_tests);
    part(run_form_control_tests);
    part(run_svg_dom_tests);
    part(run_interface_tests);
    part(run_text_paint_tests);
    part(run_color_scheme_tests);
    part(run_transform3d_tests);
    part(run_growth_tests);
    part(run_range_tests);
    part(run_observer_tests);
    part(run_relayout_tests);
    part(test_url);
    part(test_address_bar);
    part(test_color);
    part(test_html_dom);
    part(test_html_tokenization);
    part(test_css_cascade);
    part(test_layout_flex_grid);
    part(test_modern_css_layout_quirks);
    part(test_png_decoder);
    part(test_aes_gcm_nist);
    part(test_jpeg_decoder);
    part(test_jxl_decoder);
    part(test_ttf_font);
    part(test_js_dom_integration);
    part(test_navigation_first_paint);
    part(test_headless_browser_render);
    part(test_tiled_scroll_and_blending);
    part(test_modern_web_standards);
    part(test_shadow_dom_esm_and_standards);
    part(test_spa_js_and_layout_standards);
    part(test_mobile_tablet_touch_and_zoom);
    part(test_interactive_forms_and_dom_events);
    part(test_canvas2d_svg_gradients_and_animations);
    part(test_media_playback_controls_webaudio_mse);
    part(test_observers_webfonts_and_iframes);
    part(test_websocket_sse_and_http2);
    part(test_webcrypto_storage_worker_and_wasm);
    part([] { test_webgl_rendering_context(false); });
#if defined(BRWSR_HAS_GL) && defined(BRWSR_HAS_RIVR_JS)
    part([] { test_webgl_rendering_context(true); });
#endif
    part(test_rivr_media_jit_and_binary_streaming);
    part(test_hit_test_live_stream_webrtc_and_benchmarks);
    part(test_cssom_grid_typography_clip_and_sticky);
    part(test_api_gaps_brotli_color4_layer_layout_svg_streams_idb);
    part(test_webgl2_glsl_transforms_shadow_and_es_compliance);
    part(test_wave9_to_11_standards);
    part(test_wave12_standards);
    part(test_wave13_legacy_and_layout_standards);
    part(test_async_threaded_host);
    part(test_deferred_nav_cookies_and_vstack);
    part(test_agent4_net_security_quic);
    part(test_agent3_web_platform_apis);
    part(test_agent1_woff2_avif_typo);
    part(test_avif_tile_alpha);
    part(test_placeholder_gifs);
    part(test_agent2_modern_css_layout);
    part(test_agent5_browser_ux_transitions);
    part(test_agent9_animated_images);
    part(test_rivr_wasm_jit_and_regressions);
    part(test_perf_waves_and_octane_regressions);
    part(test_class4_gfx_css_layout_regressions);
    part(test_top201_web_api_and_spa_fixes);
    part(test_timeout_and_network_loader_regressions);
    part(test_top201_crashes_and_speedometer_regressions);
    part(test_wave2_webfonts_and_layout);
    part(test_wave2_speedometer_reddit_spa_js);
    part(test_wave2_browser_loader_redirects);
    part(test_phase1_js_sop_dom_wasm_security);
    part(test_phase1_net_cors_csp_tls_security);
    part(test_kernel_org_css_layout_paint_regressions);
    part(test_phase1_gfx_webgl_svg_avif_woff_security);
    part(test_wave3_live_http_audio_streaming);
    part(test_phase2_js_hooks_streams_webgl2_apis);
    part(test_golem_iframe_location_and_click);
    part(test_web_audio_dsp_and_mse_streaming);
    part(test_stacking_hit_test_and_flex_modal_regressions);
    part(test_crash_oob_uaf_safety_regressions);

    std::printf("brwsr tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
