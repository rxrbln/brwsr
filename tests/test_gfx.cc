// Pixel tests for painting, the software and GL renderers, canvas and SVG
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"
#include "gfx/canvas.h"
#include "gfx/image.h"
#include "gfx/sw_raster.h"

#include <cstdio>
#include <cstdlib>
#include <string>

void run_gfx_tests();
extern int g_gfx_pass, g_gfx_fail;
int g_gfx_pass = 0, g_gfx_fail = 0;

namespace {

using namespace brwsr;

#define CHECK(cond) do { \
    if (cond) { ++g_gfx_pass; } \
    else { ++g_gfx_fail; std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond); } \
} while (0)

bool near_px(const uint8_t* p, int r, int g, int b, int tol, const char* what, int x, int y) {
    const bool ok = std::abs(p[0] - r) <= tol && std::abs(p[1] - g) <= tol && std::abs(p[2] - b) <= tol;
    if (!ok) {
        std::fprintf(stderr, "  %s (%d,%d): got %d,%d,%d want %d,%d,%d\n", what, x, y,
                     p[0], p[1], p[2], r, g, b);
    }
    return ok;
}

// Renders one page with the software tile renderer and gives access to its pixels.
struct Page {
    Browser b;
    explicit Page(const std::string& body, int w = 1000, int h = 700)
        : b(w, h, true) {
        b.load_html("<!DOCTYPE html><html><body style=\"margin:0;background:#fff\"><i id=out hidden></i>" + body +
                    "</body></html>", Url{});
        b.render_software();
    }
    // Detaches the callback, as load_html() does, because it uses members destroyed before the document.
    ~Page() { const_cast<Document*>(b.document())->on_node_destroyed = nullptr; }
    Page(const Page&) = delete;
    Page& operator=(const Page&) = delete;
    // Text the page's script stored in the hidden #out element.
    std::string out() {
        const auto* n = b.document()->get_element_by_id("out");
        return n ? n->text_content() : std::string();
    }
    const uint8_t* at(int x, int y) const {
        const auto& sw = b.software_renderer();
        return sw.pixels() + (static_cast<size_t>(y) * sw.width() + x) * 4u;
    }
    bool is(int x, int y, int r, int g, int bl, int tol = 3) const {
        return near_px(at(x, y), r, g, bl, tol, "page", x, y);
    }
};

void test_canvas_size() {
    Page p(R"HTML(<canvas id=w width=2560 height=20 style="display:block"></canvas>
        <canvas id=h width=10 height=5000 style="display:block"></canvas><script>
        const x = document.getElementById('w').getContext('2d');
        x.fillStyle = '#f00'; x.fillRect(0, 0, 100, 20);
        x.fillStyle = '#00f'; x.fillRect(100, 0, 100, 20);
        x.fillRect(2500, 0, 60, 20);
        const d = x.getImageData(2550, 5, 1, 1).data;
        const y = document.getElementById('h').getContext('2d');
        y.fillStyle = '#0f0'; y.fillRect(0, 0, 10, 100); y.fillRect(0, 4990, 10, 10);
        const e = y.getImageData(5, 4995, 1, 1).data;
        document.getElementById('out').textContent = [d[0], d[1], d[2], d[3], e[1], e[3]].join();
        </script>)HTML");
    CHECK(p.is(50, 10, 255, 0, 0));
    CHECK(p.is(150, 10, 0, 0, 255));
    CHECK(p.is(5, 60, 0, 255, 0));
    CHECK(p.out() == "0,0,255,255,255,255");

    // A canvas over the memory budget reports its size, but keeps no pixels and is not re-created.
    Canvas2D big(nullptr, 1000000, 1000000);
    CHECK(big.width() == 1000000 && big.height() == 1000000 && big.image()->rgba.empty());
    big.fill_rect(0, 0, 10, 10);
    big.stroke_rect(0, 0, 10, 10);
    big.clear_rect(0, 0, 10, 10);
    CHECK(!big.image()->valid());
}

// Array-like image data is accepted only if it holds all the pixels its size claims.
void test_put_image_data_bounds() {
    Page p(R"HTML(<canvas id=c width=20 height=20></canvas><script>
        const x = document.getElementById('c').getContext('2d');
        x.putImageData({ width: 1000000, height: 1000000, data: { 0: 255, 3: 255 } }, 0, 0);
        const a = x.getImageData(0, 0, 1, 1).data;
        x.putImageData({ width: 1, height: 1, data: { 0: 10, 1: 20, 2: 300, 3: 255 } }, 1, 0);
        const b = x.getImageData(1, 0, 1, 1).data;
        document.getElementById('out').textContent = [a[0], a[3], b[0], b[1], b[2], b[3]].join();
        </script>)HTML");
    CHECK(p.out() == "0,0,10,20,255,255");
}

} // namespace

void run_gfx_tests() {
    test_canvas_size();
    test_put_image_data_bounds();
    std::printf("gfx tests: %d passed, %d failed\n", g_gfx_pass, g_gfx_fail);
}
