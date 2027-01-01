// CSS Transforms 2: matrices, perspective, shared 3D spaces, hit testing and rectangles
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"
#include "gfx/display_index.h"
#include "gfx/matrix.h"

#include <cmath>
#include <cstdio>
#include <string>

void record_test_result(bool ok, const char* file, int line, const char* expr);
void run_transform3d_tests();

using namespace brwsr;

namespace {

#define CHECK(cond) record_test_result((cond), __FILE__, __LINE__, #cond)

constexpr double kTurn = 6.283185307179586;

bool near(double a, double b, double by = 1e-3) {
    if (std::fabs(a - b) <= by) return true;
    std::fprintf(stderr, "  got: %g, want: %g\n", a, b);
    return false;
}

struct Scene {
    Browser b{600, 400, true};
    explicit Scene(const std::string& body) {
        b.load_html("<!doctype html><style>body { margin: 0 } .s { position: absolute; left: 100px; top: 100px; width: 100px; height: 100px }"
                    " .s * { box-sizing: border-box } .c { width: 100px; height: 100px; transform-style: preserve-3d }"
                    " .f { position: absolute; left: 0; top: 0; width: 100px; height: 100px }</style>" + body, Url::parse("https://space.test/"));
        b.render_software();
    }
    std::string eval(const std::string& js) {
        std::string res, err;
        if (!b.js_engine().eval(js, &res, &err)) res = "error: " + err;
        return res;
    }
    std::string css(const char* id, const char* prop) { return eval("getComputedStyle(document.getElementById('" + std::string(id) + "'))['" + prop + "']"); }
    bool rect(const char* id, double x, double y, double w, double h) {
        const std::string s = eval("var r = document.getElementById('" + std::string(id) + "').getBoundingClientRect(); [r.x, r.y, r.width, r.height].join(' ')");
        double v[4] = {};
        if (std::sscanf(s.c_str(), "%lf %lf %lf %lf", &v[0], &v[1], &v[2], &v[3]) != 4) return false;
        const bool a = near(v[0], x, 0.02), c = near(v[1], y, 0.02), d = near(v[2], w, 0.02), e = near(v[3], h, 0.02);
        return a && c && d && e;
    }
    std::string hit(float x, float y) {
        const Node* n = b.layout_root()->hit_test(x, y);
        while (n && !n->is_element()) n = n->parent;
        return n ? std::string(n->id_attr()) : std::string();
    }
    bool is(int x, int y, int r, int g, int bl) {
        const auto& sw = b.software_renderer();
        const uint8_t* p = sw.pixels() + (static_cast<size_t>(y) * static_cast<size_t>(sw.width()) + static_cast<size_t>(x)) * 4u;
        if (std::abs(p[0] - r) <= 3 && std::abs(p[1] - g) <= 3 && std::abs(p[2] - bl) <= 3) return true;
        std::fprintf(stderr, "  (%d,%d): %d,%d,%d\n", x, y, p[0], p[1], p[2]);
        return false;
    }
};

bool expect(const std::string& got, const std::string& want) {
    if (got != want) std::fprintf(stderr, "  got:  %s\n  want: %s\n", got.c_str(), want.c_str());
    return got == want;
}

void test_matrices() {
    const Mat4 m = Mat4::perspective(500) * Mat4::translate(10, 20, 30) * Mat4::rotate(1, 2, 3, 0.7) * Mat4::scale(2, 3, 4);
    Mat4 back;
    CHECK(m.invert(back));
    const Mat4 one = m * back;
    for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) CHECK(near(one.m[r][c], r == c ? 1.0 : 0.0, 1e-9));
    CHECK(near(Mat4::rotate(0, 1, 0, kTurn / 8).determinant(), 1.0) && Mat4::rotate(0, 0, 1, 1.0).is_2d() && !Mat4::translate(0, 0, 1).is_2d());
    CHECK(Mat4::rotate(0, 1, 0, kTurn / 3).shows_back() && !Mat4::rotate(0, 1, 0, kTurn / 6).shows_back());
    CHECK(!Mat4::scale(1, 0, 1).invert(back));

    // Twice as near is twice as large; behind the viewer there is nothing
    const Planar half(Mat4::perspective(100) * Mat4::translate(0, 0, 50));
    float x = 10, y = 20;
    CHECK(half.map(x, y) && near(x, 20) && near(y, 40));
    const Planar behind(Mat4::perspective(100) * Mat4::translate(0, 0, 150));
    CHECK(!behind.map(x, y) && behind.map_quad({0, 0, 10, 10}).empty());
    Planar there(m), here;
    x = 7, y = -5;
    CHECK(there.invert(here) && there.map(x, y) && here.map(x, y) && near(x, 7, 0.01) && near(y, -5, 0.01));

    // A turn stays a turn on the way
    const Mat4 mid = mix_matrices(Mat4{}, Mat4::rotate(0, 1, 0, kTurn / 4), 0.5), want = Mat4::rotate(0, 1, 0, kTurn / 8);
    for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) CHECK(near(mid.m[r][c], want.m[r][c], 1e-6));
}

void test_computed_values() {
    Scene p("<div class=s><div id=a class=f style='transform: translate3d(10px, 20%, 5px) scaleZ(2)'></div>"
            "<div id=b class=f style='transform: rotate(0deg); rotate: x 45deg; scale: 1 2 3; translate: 1px 2px 3px; perspective: 200px; perspective-origin: left 30px;"
            " transform-style: preserve-3d; backface-visibility: hidden; transform-origin: 10% 20px 5px'></div>"
            "<div id=c class=f style='transform: rotateX(10px); transform: rotate3d(1, 2, 3)'></div>"
            "<div id=d class=f style='transform-style: preserve-3d; overflow: hidden; perspective: none'></div></div>");
    CHECK(expect(p.css("a", "transform"), "matrix3d(1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 2, 0, 10, 20, 5, 1)"));
    CHECK(expect(p.css("b", "transform"), "matrix(1, 0, 0, 1, 0, 0)"));
    CHECK(expect(p.css("b", "rotate"), "x 45deg") && expect(p.css("b", "scale"), "1 2 3") && expect(p.css("b", "translate"), "1px 2px 3px"));
    CHECK(expect(p.css("b", "perspective"), "200px") && expect(p.css("b", "perspectiveOrigin"), "0px 30px"));
    CHECK(expect(p.css("b", "transformStyle"), "preserve-3d") && expect(p.css("b", "backfaceVisibility"), "hidden"));
    CHECK(expect(p.css("b", "transformOrigin"), "10px 20px 5px"));
    CHECK(expect(p.css("c", "transform"), "none") && expect(p.css("c", "backfaceVisibility"), "visible"));
    CHECK(expect(p.css("d", "perspective"), "none") && expect(p.css("d", "transformStyle"), "preserve-3d"));
}

void test_perspective() {
    // At a distance of 200px, 100px nearer is twice as large, around the middle of the parent
    Scene p("<div class=s style='perspective: 200px'><div id=a class=f style='transform: translateZ(100px); background: #f00'></div></div>"
            "<div class=s style='left: 400px; perspective: 200px; perspective-origin: 0 0'><div id=b class=f style='transform: translateZ(-200px); background: #00f'><i id=in style='position: absolute; left: 50px; top: 0; width: 50px; height: 50px'></i></div></div>");
    CHECK(p.rect("a", 50, 50, 200, 200) && p.rect("b", 400, 100, 50, 50) && p.rect("in", 425, 100, 25, 25));
    CHECK(p.is(55, 55, 255, 0, 0) && p.is(245, 245, 255, 0, 0) && p.is(45, 150, 255, 255, 255));
    CHECK(p.is(445, 145, 0, 0, 255) && p.is(455, 120, 255, 255, 255));
    CHECK(expect(p.hit(55, 55), "a") && expect(p.hit(440, 110), "in") && expect(p.hit(455, 120), ""));
    CHECK(expect(p.eval("a.offsetWidth + ' ' + b.offsetWidth"), "100 100"));

    // The right side goes away from the viewer, so it is smaller
    Scene t("<div class=s style='perspective: 200px'><div id=a class=f style='transform: rotateY(60deg); background: #f00'></div></div>");
    const double s = std::sin(kTurn / 6) * 50, c = std::cos(kTurn / 6) * 50, n = 200.0 / (200.0 - s), f = 200.0 / (200.0 + s);
    CHECK(t.rect("a", 150 - c * n, 150 - 50 * n, c * n + c * f, 100 * n));
    CHECK(expect(t.hit(static_cast<float>(150 - c * n + 2), 110), "a") && !t.hit(static_cast<float>(150 + c * f + 3), 150).starts_with("a"));
}

void test_shared_space() {
    const std::string faces = "<div id=back class=f style='transform: rotateY(180deg) translateZ(50px); background: #00f'></div>"
                              "<div id=front class=f style='transform: translateZ(50px); background: #f00'></div>"
                              "<div id=right class=f style='transform: rotateY(90deg) translateZ(50px); background: #0f0'></div>";
    // Whatever the order of the document, the nearest face is on top
    Scene p("<div class=s><div class=c>" + faces + "</div></div><div class=s style='left: 400px'><div class=c style='transform: rotateY(180deg)'>" + faces + "</div></div>"
            "<div class=s style='top: 250px'><div class=c style='transform: rotateY(-90deg)'>" + faces + "</div></div>");
    CHECK(p.is(150, 150, 255, 0, 0) && p.is(450, 150, 0, 0, 255) && p.is(150, 300, 0, 255, 0));
    CHECK(expect(p.hit(150, 150), "front") && expect(p.hit(450, 150), "back") && expect(p.hit(150, 300), "right"));

    // Without preserve-3d the order of the document counts; the matrices still do
    Scene flat("<div class=s><div class=c style='transform-style: flat'><div id=near class=f style='transform: translateZ(50px); background: #f00'></div>"
               "<div id=far class=f style='transform: translateZ(-50px); background: #00f'></div></div></div>"
               "<div class=s style='left: 400px'><div class=c style='overflow: hidden'><div class=f style='transform: translateZ(50px); background: #f00'></div>"
               "<div class=f style='transform: translateZ(-50px); background: #00f'></div></div></div>");
    CHECK(flat.is(150, 150, 0, 0, 255) && expect(flat.hit(150, 150), "far") && flat.is(450, 150, 0, 0, 255));

    // Planes of the same depth stay in the order of the document, and z-index
    Scene same("<div class=s><div class=c><div class=f style='transform: translateZ(0); z-index: 1; background: #f00'></div>"
               "<div class=f style='transform: translateZ(0); background: #00f'></div></div></div>");
    CHECK(same.is(150, 150, 255, 0, 0));

    // A negative z-index is above the background of the box, and below its content
    const std::string text = "<span id=text style='display: inline-block; width: 20px; height: 20px; background: #0f0'></span>";
    const std::string below = "<div id=below class=f style='z-index: -100; transform: translateZ(0); background: #f00'></div>";
    Scene under("<div class=s><div class=c><div id=face class=f style='transform: translateZ(0); transform-style: preserve-3d; background: #000'>" + text + below + "</div></div></div>"
                "<div class=s style='left: 400px; isolation: isolate; background: #000; font: 80px/1 sans-serif; color: #0f0'>\xE2\x96\x88<div class=f style='z-index: -1; background: #f00'></div></div>");
    CHECK(under.is(110, 105, 0, 255, 0) && under.is(150, 170, 255, 0, 0) && expect(under.hit(110, 105), "text") && expect(under.hit(150, 170), "below"));
    CHECK(under.is(415, 140, 0, 255, 0) && under.is(490, 190, 255, 0, 0));
}

void test_backface() {
    const std::string card = "<div id=a class=f style='backface-visibility: hidden; background: #f00'></div>"
                             "<div id=b class=f style='backface-visibility: hidden; transform: rotateY(180deg); background: #0f0'></div>";
    Scene p("<div class=s><div class=c>" + card + "</div></div><div class=s style='left: 400px'><div class=c style='transform: rotateY(180deg)'>" + card + "</div></div>"
            "<div class=s style='top: 250px'><div class=f style='backface-visibility: hidden; transform: rotateX(180deg); background: #00f'></div></div>");
    CHECK(p.is(150, 150, 255, 0, 0) && p.is(450, 150, 0, 255, 0) && p.is(150, 300, 255, 255, 255));
    CHECK(expect(p.hit(150, 150), "a") && expect(p.hit(450, 150), "b"));
}

void test_rects_and_fixed_boxes() {
    Scene p("<div class=s style='transform: scale(2) rotate(90deg)'><div id=in style='width: 50px; height: 20px'></div></div>"
            "<div id=t style='position: absolute; left: 300px; top: 50px; width: 100px; height: 100px; transform: scale(1)'>"
            "<div><div id=f style='position: fixed; left: 10px; bottom: 5px; width: 20px; height: 20px; background: #f00'></div></div></div>"
            "<div id=far style='position: fixed; left: 10px; top: 5px; width: 20px; height: 20px'></div>");
    CHECK(p.rect("in", 210, 50, 40, 100)); // the upper left corner is at the upper right
    CHECK(p.rect("f", 310, 125, 20, 20) && p.is(320, 135, 255, 0, 0) && p.rect("far", 10, 5, 20, 20));
    CHECK(expect(p.eval("document.elementFromPoint(245, 60).id"), "in"));
}

} // namespace

void run_transform3d_tests() {
    test_matrices();
    test_computed_values();
    test_perspective();
    test_shared_space();
    test_backface();
    test_rects_and_fixed_boxes();
}
