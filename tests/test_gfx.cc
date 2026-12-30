// Pixel tests for painting, the software and GL renderers, canvas and SVG
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"
#include "gfx/blur.h"
#include "gfx/canvas.h"
#include "gfx/gl_renderer.h"
#include "gfx/image.h"
#include "gfx/sw_raster.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#ifdef BRWSR_HAS_GL
#include <GL/gl.h>
#include <dlfcn.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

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

#ifdef BRWSR_HAS_GL
// Makes a software OpenGL context current without a display server. EGL is loaded at run time and
// declared here, because the krnl EGL headers come first in the include path.
bool make_gl_context(int w, int h) {
    setenv("__EGL_VENDOR_LIBRARY_FILENAMES", "/usr/share/glvnd/egl_vendor.d/50_mesa.json", 1);
    setenv("EGL_PLATFORM", "surfaceless", 1);
    setenv("LIBGL_ALWAYS_SOFTWARE", "1", 1);
    void* lib = dlopen("libEGL.so.1", RTLD_NOW | RTLD_GLOBAL);
    if (!lib) return false;
    void* syms[7];
    const char* names[7] = {"eglGetDisplay", "eglInitialize", "eglBindAPI", "eglChooseConfig",
                            "eglCreatePbufferSurface", "eglCreateContext", "eglMakeCurrent"};
    for (int i = 0; i < 7; ++i) if (!(syms[i] = dlsym(lib, names[i]))) return false;
    using P = void*;
    auto get_display = reinterpret_cast<P (*)(P)>(syms[0]);
    auto initialize = reinterpret_cast<unsigned (*)(P, int*, int*)>(syms[1]);
    auto bind_api = reinterpret_cast<unsigned (*)(unsigned)>(syms[2]);
    auto choose = reinterpret_cast<unsigned (*)(P, const int*, P*, int, int*)>(syms[3]);
    auto pbuffer = reinterpret_cast<P (*)(P, P, const int*)>(syms[4]);
    auto context = reinterpret_cast<P (*)(P, P, P, const int*)>(syms[5]);
    auto current = reinterpret_cast<unsigned (*)(P, P, P, P)>(syms[6]);
    P dpy = get_display(nullptr);
    int major = 0, minor = 0, n = 0;
    if (!dpy || !initialize(dpy, &major, &minor) || !bind_api(0x30A2 /* EGL_OPENGL_API */)) return false;
    const int cfg_attr[] = {0x3033, 0x0001, 0x3040, 0x0008, // pbuffer surface, desktop GL
                            0x3024, 8, 0x3021, 8, 0x3026, 8, 0x3038}; // red, alpha and stencil bits
    P cfg = nullptr;
    if (!choose(dpy, cfg_attr, &cfg, 1, &n) || n < 1) return false;
    const int size[] = {0x3057, w, 0x3056, h, 0x3038};
    P surface = pbuffer(dpy, cfg, size);
    P ctx = context(dpy, cfg, nullptr, nullptr);
    return surface && ctx && current(dpy, surface, surface, ctx);
}
#endif

constexpr int kGlW = 640, kGlH = 420;

// Draws the same list with both renderers.
struct Both {
    FontEngine fonts;
    SoftwareRenderer sw;
    GlRenderer gl;
    std::vector<uint8_t> gl_px;

    void draw(const DisplayList& dl) {
        sw.resize(kGlW, kGlH);
        sw.render(dl, fonts);
#ifdef BRWSR_HAS_GL
        gl.render(dl, fonts, kGlW, kGlH);
        const size_t stride = static_cast<size_t>(kGlW) * 4u;
        std::vector<uint8_t> up(stride * kGlH);
        glReadPixels(0, 0, kGlW, kGlH, GL_RGBA, GL_UNSIGNED_BYTE, up.data());
        gl_px.resize(up.size());
        for (size_t y = 0; y < static_cast<size_t>(kGlH); ++y)
            std::memcpy(gl_px.data() + y * stride, up.data() + (kGlH - 1 - y) * stride, stride);
#endif
    }
    const uint8_t* at(const uint8_t* px, int x, int y) const { return px + (static_cast<size_t>(y) * kGlW + x) * 4u; }
    bool is(int x, int y, int r, int g, int b, int tol = 3) const {
        const bool a = near_px(at(sw.pixels(), x, y), r, g, b, tol, "software", x, y);
        const bool c = near_px(at(gl_px.data(), x, y), r, g, b, tol, "gl", x, y);
        return a && c;
    }
    // True if no channel in the area differs by more than `tol`.
    bool same(int x0, int y0, int x1, int y1, int tol) const {
        int worst = 0, wx = 0, wy = 0;
        for (int y = y0; y < y1; ++y) {
            for (int x = x0; x < x1; ++x) {
                for (int k = 0; k < 3; ++k) {
                    const int d = std::abs(at(sw.pixels(), x, y)[k] - at(gl_px.data(), x, y)[k]);
                    if (d > worst) { worst = d; wx = x; wy = y; }
                }
            }
        }
        if (worst <= tol) return true;
        const uint8_t* a = at(sw.pixels(), wx, wy);
        const uint8_t* c = at(gl_px.data(), wx, wy);
        std::fprintf(stderr, "  (%d,%d): software %d,%d,%d gl %d,%d,%d\n", wx, wy, a[0], a[1], a[2], c[0], c[1], c[2]);
        return false;
    }
};

// Runs `fn` with a GL context in a child process, so the context cannot affect other tests.
// Has to be called before this process starts any thread.
void with_gl(const std::function<void(Both&)>& fn) {
#ifdef BRWSR_HAS_GL
    std::fflush(nullptr);
    int fd[2];
    if (pipe(fd) != 0) return;
    const pid_t pid = fork();
    if (pid == 0) {
        close(fd[0]);
        alarm(300);
        int res[3] = {0, 0, 0};
        if (make_gl_context(kGlW, kGlH)) {
            g_gfx_pass = g_gfx_fail = 0;
            Both both;
            if (both.gl.init()) {
                fn(both);
                res[0] = 1;
                res[1] = g_gfx_pass;
                res[2] = g_gfx_fail;
            }
        }
        const bool sent = write(fd[1], res, sizeof(res)) == static_cast<ssize_t>(sizeof(res));
        std::fflush(nullptr);
        _exit(sent ? 0 : 1);
    }
    close(fd[1]);
    int res[3] = {0, 0, 0};
    const bool got = pid > 0 && read(fd[0], res, sizeof(res)) == static_cast<ssize_t>(sizeof(res));
    close(fd[0]);
    int status = 0;
    if (pid > 0) waitpid(pid, &status, 0);
    CHECK(got && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    if (got && !res[0]) std::printf("SKIP: GL comparison tests, no EGL software context available\n");
    g_gfx_pass += res[1];
    g_gfx_fail += res[2];
#else
    (void)fn;
    std::printf("SKIP: GL comparison tests, built without GL\n");
#endif
}

std::shared_ptr<Image> make_image(int w, int h, const std::function<Color(int, int)>& px) {
    auto img = std::make_shared<Image>();
    img->width = w;
    img->height = h;
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const Color c = px(x, y);
            img->rgba.insert(img->rgba.end(), {c.r, c.g, c.b, c.a});
        }
    }
    return img;
}

DrawCmd image_cmd(Rect r, std::shared_ptr<Image> img) {
    DrawCmd cmd;
    cmd.op = DrawOp::Image;
    cmd.rect = r;
    cmd.image = std::move(img);
    return cmd;
}

void test_gl_images(Both& t) {
    DisplayList dl;
    dl.clear_color = Color::black();
    // 20x20 cells of 5x5 px images: more than the 64 tiles that were drawn once.
    const auto tile = make_image(5, 5, [](int x, int) { return x < 2 ? Color::rgb(255, 0, 0) : Color::rgb(0, 0, 255); });
    DrawCmd c = image_cmd({10, 10, 100, 100}, tile);
    c.tile = {8, 10, 5, 5};
    c.repeat_x = c.repeat_y = true;
    dl.cmds.push_back(c);
    c.rect = {120, 10, 100, 5};
    c.tile = {120, 10, 5, 5};
    c.repeat_y = false;
    dl.cmds.push_back(c);
    // The hidden white of transparent texels must not appear when the image is enlarged.
    const auto edge = make_image(2, 1, [](int x, int) { return x ? Color::rgba(255, 255, 255, 0) : Color::rgb(255, 0, 0); });
    dl.cmds.push_back(image_cmd({10, 150, 64, 20}, edge));
    // A reduced fine checkerboard is an even grey.
    const auto checker = make_image(512, 512, [](int x, int y) { return ((x + y) & 1) ? Color::white() : Color::black(); });
    dl.cmds.push_back(image_cmd({120, 150, 50, 50}, checker));
    dl.cmds.push_back(image_cmd({200.4f, 150.4f, 30, 30}, tile));
    DrawCmd round = image_cmd({250, 150, 60, 60}, edge);
    round.radius = 30;
    round.filter_invert = 1.0f;
    dl.cmds.push_back(round);
    t.draw(dl);
    CHECK(t.is(105, 105, 0, 0, 255));
    CHECK(t.is(108, 108, 255, 0, 0));
    CHECK(t.is(112, 60, 0, 0, 0));
    CHECK(t.is(216, 12, 255, 0, 0) && t.is(216, 16, 0, 0, 0));
    CHECK(t.is(12, 160, 255, 0, 0));
    CHECK(t.is(42, 160, 124, 0, 0, 6));
    CHECK(t.is(140, 170, 128, 128, 128, 4));
    CHECK(t.is(260, 180, 0, 255, 255) && t.is(252, 152, 0, 0, 0));
    CHECK(t.same(0, 0, 245, kGlH, 6));
}

DrawCmd gradient_cmd(Rect r, GpuGradientKind kind, std::initializer_list<GpuGradientStop> stops,
                     float x0, float y0, float x1, float y1) {
    auto gp = std::make_shared<GpuGradientParams>();
    gp->kind = kind;
    gp->x0 = x0; gp->y0 = y0; gp->x1 = x1; gp->y1 = y1;
    for (const auto& st : stops) gp->stops[gp->stop_count++] = st;
    DrawCmd cmd;
    cmd.op = DrawOp::Gradient;
    cmd.rect = r;
    cmd.gradient = gp;
    return cmd;
}

void test_gl_gradients(Both& t) {
    const GpuGradientStop red{Color::rgb(255, 0, 0), 0.0f}, clear{Color::clear(), 1.0f};
    const GpuGradientStop blue{Color::rgb(0, 0, 255), 0.5f}, white{Color::rgba(255, 255, 255, 128), 1.0f};
    DisplayList dl;
    dl.cmds.push_back(gradient_cmd({10, 10, 200, 40}, GpuGradientKind::Linear, {red, clear}, 0, 0, 200, 0));
    dl.cmds.push_back(gradient_cmd({10, 60, 200, 100}, GpuGradientKind::Linear, {red, blue, white}, 0, 0, 0, 100));
    dl.cmds.push_back(gradient_cmd({10, 170, 200, 100}, GpuGradientKind::Radial, {red, blue, clear}, 100, 50, 100, 50));
    dl.cmds.push_back(gradient_cmd({220, 10, 150, 150}, GpuGradientKind::Conic, {red, blue, white}, 75, 75, 0.5f, 0));
    dl.cmds.push_back(gradient_cmd({220, 170, 200, 100}, GpuGradientKind::Linear, {red, {Color::rgb(0, 0, 255), 0.1f}}, 0, 0, 200, 100));
    auto rep = std::make_shared<GpuGradientParams>(*dl.cmds.back().gradient);
    rep->repeating = true;
    dl.cmds.back().gradient = rep;
    t.draw(dl);
    // The colour of a transparent stop has no weight: half way, red is still pure.
    CHECK(t.is(110, 30, 255, 127, 127));
    CHECK(t.is(110, 110, 0, 0, 255, 6));
    CHECK(t.same(0, 0, 215, 300, 4));
}

void test_gradient_page() {
    Page p(R"HTML(<div style="background:#000;width:300px"><div style="width:200px;height:40px;
        background:linear-gradient(90deg,#fff,rgba(0,0,0,0))"></div></div>)HTML");
    CHECK(p.is(100, 20, 127, 127, 127));
    CHECK(p.is(150, 20, 63, 63, 63));
}

void test_transforms() {
    // A subtree much larger than the window keeps its full resolution.
    Page p(R"HTML(<div style="transform:scale(2);transform-origin:0 0;width:400px;height:6000px">
        <div style="height:101px"></div><div style="height:1px;width:300px;background:#000"></div></div>)HTML");
    CHECK(p.is(100, 201, 255, 255, 255));
    CHECK(p.is(100, 202, 0, 0, 0) && p.is(100, 203, 0, 0, 0));
    CHECK(p.is(100, 204, 255, 255, 255));

    Page r(R"HTML(<div style="transform:translate(500px,0) rotate(90deg);transform-origin:0 0;width:3000px;height:400px">
        <div style="margin-left:300px;width:2px;height:400px;background:#000"></div></div>)HTML");
    CHECK(r.is(300, 298, 255, 255, 255));
    CHECK(r.is(300, 300, 0, 0, 0) && r.is(300, 301, 0, 0, 0));
    CHECK(r.is(300, 303, 255, 255, 255));

    // Nesting has no limit: 40 quarter turns end up where they started.
    std::string body;
    for (int i = 0; i < 40; ++i) body += "<div style='transform:rotate(90deg);width:100px;height:100px'>";
    body += "<div style='width:50px;height:50px;background:#f00'></div>";
    for (int i = 0; i < 40; ++i) body += "</div>";
    Page n(body);
    CHECK(n.is(25, 25, 255, 0, 0));
    CHECK(n.is(75, 75, 255, 255, 255));
}

void test_rounded_clip() {
    Page p(R"HTML(<div style="width:200px;height:200px;border-radius:50%;overflow:hidden">
        <div style="width:200px;height:200px;background:linear-gradient(#00f,#00f)"></div></div>
        <div style="width:200px;height:200px;clip-path:polygon(0 0,100% 0,0 100%)">
        <div style="width:200px;height:200px;background:#0a0"></div></div>)HTML");
    CHECK(p.is(100, 100, 0, 0, 255) && p.is(2, 100, 0, 0, 255));
    CHECK(p.is(10, 10, 255, 255, 255) && p.is(190, 190, 255, 255, 255));
    CHECK(p.is(100, 1, 0, 0, 255));
    CHECK(p.is(50, 250, 0, 170, 0) && p.is(150, 380, 255, 255, 255));
}

// The cost of a blur follows the size of the buffer, not the radius a page asks for.
void test_huge_blur() {
    constexpr int kN = 64;
    auto edge = [](int channels) { // left half black, right half white
        std::vector<uint8_t> px(static_cast<size_t>(kN * kN * channels));
        for (size_t i = 0; i < px.size(); ++i)
            px[i] = (i / static_cast<size_t>(channels)) % kN >= kN / 2 ? 255 : 0;
        return px;
    };
    for (float sigma : {1e5f, 1e6f, 1e9f, std::numeric_limits<float>::infinity()}) {
        auto px = edge(4);
        gaussian_blur(px.data(), kN, kN, 4, sigma, sigma, true);
        CHECK(near_px(px.data(), 127, 127, 127, 1, "extended edges", 0, 0));
        CHECK(near_px(px.data() + px.size() - 4, 127, 127, 127, 1, "extended edges", kN - 1, kN - 1));
        px = edge(4);
        gaussian_blur(px.data(), kN, kN, 4, sigma, sigma, false);
        CHECK(*std::max_element(px.begin(), px.end()) == 0);
        CHECK(blur_margin(sigma) > 100000 && blur_margin(sigma) < (1 << 30));
    }
    // Both methods agree with the exact Gaussian where one takes over from the other.
    for (bool extend : {true, false}) {
        for (float sigma : {3.99f * kN, 4.01f * kN}) {
            const auto src = edge(1);
            auto px = src;
            gaussian_blur(px.data(), kN, kN, 1, sigma, 0.0f, extend);
            int worst = 0;
            for (int x = 0; x < kN; ++x) {
                double acc = 0.0, sum = 0.0;
                const int r = static_cast<int>(sigma * 5.0f);
                for (int k = -r; k <= r; ++k) {
                    const double g = std::exp(-0.5 * k * k / (static_cast<double>(sigma) * sigma));
                    const int i = x + k;
                    sum += g;
                    if (extend || (i >= 0 && i < kN)) acc += g * src[static_cast<size_t>(std::clamp(i, 0, kN - 1))];
                }
                worst = std::max(worst, std::abs(px[static_cast<size_t>(x)] - static_cast<int>(acc / sum + 0.5)));
            }
            CHECK(worst <= 2);
        }
    }
    for (const char* len : {"1000000px", "1000000000px"}) {
        Page p(std::string("<div style=\"width:200px;height:200px;background:linear-gradient(90deg,#000 50%,#fff 50%)\">"
                           "<div style=\"width:200px;height:100px;backdrop-filter:blur(") + len + ")\"></div></div>"
               "<div style=\"margin:50px;width:100px;height:100px;background:#00f;box-shadow:0 0 " + len + " #000\"></div>");
        CHECK(p.is(5, 50, 127, 127, 127, 2) && p.is(195, 50, 127, 127, 127, 2));
        CHECK(p.is(50, 150, 0, 0, 0) && p.is(150, 150, 255, 255, 255));
        CHECK(p.is(100, 300, 0, 0, 255) && p.is(200, 300, 255, 255, 255));
    }
}

void test_gl_huge_blur(Both& t) {
    for (float blur : {1e6f, 1e9f, 1e12f}) {
        DisplayList dl;
        DrawCmd sh;
        sh.op = DrawOp::ShadowRect;
        sh.rect = {100, 100, 200, 100};
        sh.color = Color::black();
        sh.blur = blur;
        dl.cmds.push_back(sh);
        DisplayList::fill_rect_into(dl.cmds, sh.rect, Color::rgb(40, 80, 200));
        DrawCmd bd; // the backdrop has one colour, which no blur changes
        bd.op = DrawOp::BackdropBlur;
        bd.rect = {150, 130, 40, 40};
        bd.blur = blur;
        dl.cmds.push_back(bd);
        t.draw(dl);
        CHECK(t.same(0, 0, 90, 90, 1) && t.same(110, 110, 30, 80, 1));
        CHECK(t.is(20, 20, 255, 255, 255) && t.is(120, 150, 40, 80, 200));
    }
}

void test_layers() {
    // Overlapping children of a half transparent group do not show through each other.
    Page p(R"HTML(<div style="opacity:.5;width:100px;height:100px;background:#f00">
        <div style="width:50px;height:50px;background:#00f"></div></div>
        <div style="background:#0ff;width:100px;height:100px"><div style="mix-blend-mode:multiply;width:50px;height:50px;background:#ff0"></div></div>
        <div style="isolation:isolate;width:100px;height:100px"><div style="mix-blend-mode:difference;width:50px;height:50px;background:#fff"></div></div>
        <div style="filter:sepia(1);width:100px;height:100px;background:#fff"><div style="width:50px;height:50px;background:#888"></div></div>
        <div style="filter:invert(1) brightness(50%);width:100px;height:100px;background:#000"></div>)HTML");
    CHECK(p.is(25, 25, 127, 127, 255));
    CHECK(p.is(75, 75, 255, 127, 127));
    CHECK(p.is(25, 125, 0, 255, 0) && p.is(75, 175, 0, 255, 255));
    CHECK(p.is(25, 225, 255, 255, 255)); // blends with the empty isolated group, not with the page
    CHECK(p.is(25, 325, 184, 163, 127, 4));
    CHECK(p.is(50, 450, 127, 127, 127)); // the functions run in the order they are written

    Page q(R"HTML(<div style="height:500px"></div>
        <div style="filter:blur(10px);margin:0 100px;width:200px;height:100px;background:#000"></div>
        <div style="filter:drop-shadow(20px 10px 0 #f00);margin:50px 100px;width:50px;height:50px;background:#00f"></div>
        <div style="position:fixed;left:400px;top:0;opacity:.5;width:100px;height:100px;background:#f00">
        <div style="width:50px;height:50px;background:#00f"></div></div>)HTML", 600, 800);
    CHECK(q.is(200, 550, 0, 0, 0));
    CHECK(q.is(100, 550, 127, 127, 127, 8));
    // Continuous across the border of the tile bands at 512 px, also above the box itself.
    CHECK(std::abs(q.at(200, 511)[0] - q.at(200, 512)[0]) < 14);
    CHECK(q.at(200, 495)[0] < 250 && q.is(200, 460, 255, 255, 255));
    CHECK(q.is(120, 670, 0, 0, 255) && q.is(160, 700, 255, 0, 0) && q.is(110, 655, 0, 0, 255));
    CHECK(q.is(425, 25, 127, 127, 255) && q.is(475, 75, 255, 127, 127));

    // Invalid lists are ignored as a whole.
    Page v(R"HTML(<div style="filter:invert(1);filter:invert(1) blur(-1px);width:50px;height:50px;background:#fff"></div>
        <div style="filter:invert(1);filter:none;width:50px;height:50px;background:#f00"></div>)HTML");
    CHECK(v.is(25, 25, 0, 0, 0) && v.is(25, 75, 255, 0, 0));
}

void test_huge_filters() {
    for (const char* len : {"1000000px", "1000000000px"}) {
        Page p(std::string("<div style=\"height:200px\"><div style=\"filter:blur(") + len +
               ");width:100px;height:100px;background:#000\"></div></div>"
               "<div style=\"filter:drop-shadow(0 0 " + len + " #000);width:100px;height:100px;background:#00f\"></div>"
               "<div style=\"filter:drop-shadow(" + len + " " + len + " 0 #000);width:100px;height:100px;background:#0f0\"></div>"
               "<div style=\"filter:blur(" + len + ") blur(2px);width:100px;height:100px;background:#000\"></div>");
        CHECK(p.is(50, 50, 255, 255, 255) && p.is(200, 50, 255, 255, 255));
        CHECK(p.is(50, 250, 0, 0, 255) && p.is(200, 250, 255, 255, 255));
        CHECK(p.is(50, 350, 0, 255, 0) && p.is(200, 350, 255, 255, 255));
        CHECK(p.is(50, 450, 255, 255, 255));
    }
    // A wide blur runs at reduced resolution and still matches the exact profile of an edge.
    Page w("<div style=\"filter:blur(40px);margin:0 0 0 400px;width:600px;height:700px;background:#000\"></div>");
    for (int x : {300, 340, 380, 400, 420, 460, 500}) {
        const double want = 255.0 * 0.5 * std::erfc((x + 0.5 - 400.0) / (40.0 * std::sqrt(2.0)));
        CHECK(std::abs(w.at(x, 350)[0] - want) <= 4.0);
        CHECK(std::abs(w.at(x, 511)[0] - w.at(x, 512)[0]) <= 2);
    }
}

DrawCmd layer_cmd(float opacity, BlendMode blend, FilterList filters = {}) {
    return DisplayList::push_layer_cmd(std::make_shared<LayerParams>(LayerParams{opacity, blend, std::move(filters)}));
}

void test_gl_layers(Both& t) {
    DisplayList dl;
    dl.cmds.push_back(gradient_cmd({0, 0, 640, 420}, GpuGradientKind::Linear,
                                   {{Color::rgb(230, 60, 20), 0.0f}, {Color::rgb(10, 200, 240), 1.0f}}, 0, 0, 640, 420));
    for (int i = 0; i <= static_cast<int>(BlendMode::PlusLighter); ++i) {
        const float x = 10.0f + static_cast<float>(i % 6) * 60.0f, y = 10.0f + static_cast<float>(i / 6) * 60.0f;
        dl.cmds.push_back(layer_cmd(0.8f, static_cast<BlendMode>(i)));
        DisplayList::fill_rect_into(dl.cmds, {x, y, 40, 40}, Color::rgb(200, 90, 60));
        DisplayList::fill_rect_into(dl.cmds, {x + 20, y + 20, 30, 30}, Color::rgba(20, 60, 220, 180));
        DisplayList::pop_layer_into(dl.cmds);
    }
    FilterOp blur, hue, shadow;
    blur.amount = 4.0f;
    hue.kind = FilterOp::Kind::HueRotate;
    hue.amount = 90.0f;
    shadow.kind = FilterOp::Kind::DropShadow;
    shadow.dx = 8.0f;
    shadow.dy = 6.0f;
    shadow.amount = 2.0f;
    shadow.color = Color::black();
    dl.cmds.push_back(layer_cmd(1.0f, BlendMode::Normal, {blur, hue, shadow}));
    DisplayList::fill_rect_into(dl.cmds, {40, 220, 80, 60}, Color::rgb(255, 0, 0));
    dl.cmds.push_back(layer_cmd(0.5f, BlendMode::Normal)); // nested
    DisplayList::fill_rect_into(dl.cmds, {90, 240, 60, 60}, Color::rgb(0, 255, 0));
    DisplayList::pop_layer_into(dl.cmds);
    DisplayList::pop_layer_into(dl.cmds);
    // Inside a scaled group.
    const float m[6] = {2, 0, 0, 2, -200, -240};
    DisplayList::push_transform_into(dl.cmds, m, {200, 230, 80, 60});
    dl.cmds.push_back(layer_cmd(0.5f, BlendMode::Multiply));
    DisplayList::fill_rect_into(dl.cmds, {220, 230, 60, 40}, Color::rgb(90, 200, 90), 8.0f);
    DisplayList::fill_rect_into(dl.cmds, {250, 240, 60, 40}, Color::rgb(200, 90, 200));
    DisplayList::pop_layer_into(dl.cmds);
    DisplayList::pop_transform_into(dl.cmds);
    for (float sigma : {1e6f, 1e9f}) {
        blur.amount = sigma;
        dl.cmds.push_back(layer_cmd(1.0f, BlendMode::Normal, {blur}));
        DisplayList::fill_rect_into(dl.cmds, {10, 300, 60, 40}, Color::black());
        DisplayList::pop_layer_into(dl.cmds);
    }
    t.draw(dl);
    CHECK(t.same(0, 0, kGlW, kGlH, 4));
    t.draw(dl); // from the cached textures
    CHECK(t.same(0, 0, kGlW, kGlH, 4));
}

void test_tiled_background() {
    // 10x10 px image, painted 60 x 40 times.
    Page p(R"HTML(<style>div{background-image:url(data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAoAAAAKCAYAAACNMs+9AAAAGUlEQVR4nGP4z8DwHx1jEfqPVXRUIe0UAgAvJ8c55JULYQAAAABJRU5ErkJggg==)}</style>
        <div style="width:600px;height:400px"></div>
        <div style="width:600px;height:50px;background-repeat:repeat-x"></div>
        <div style="width:600px;height:50px;background-size:20px 20px;background-position:5px 5px"></div>)HTML");
    CHECK(p.is(1, 1, 255, 0, 0) && p.is(7, 1, 0, 0, 255));
    CHECK(p.is(591, 395, 255, 0, 0) && p.is(597, 395, 0, 0, 255));
    CHECK(p.is(597, 405, 0, 0, 255) && p.is(597, 415, 255, 255, 255));
    CHECK(p.is(589, 490, 255, 0, 0) && p.is(598, 490, 0, 0, 255));
}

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
    with_gl([](Both& t) { // first, before anything starts threads
        test_gl_images(t);
        test_gl_gradients(t);
        test_gl_huge_blur(t);
        test_gl_layers(t);
    });
    test_gradient_page();
    test_transforms();
    test_rounded_clip();
    test_huge_blur();
    test_layers();
    test_huge_filters();
    test_tiled_background();
    test_canvas_size();
    test_put_image_data_bounds();
    std::printf("gfx tests: %d passed, %d failed\n", g_gfx_pass, g_gfx_fail);
}
