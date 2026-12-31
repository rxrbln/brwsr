// Pixel tests for painting, the software and GL renderers, canvas and SVG
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"
#include "file_server.h"
#include "common/image_png.h"
#include "core/memory_profile.h"
#include "css/css.h"
#include "css/style.h"
#include "gfx/blur.h"
#include "gfx/canvas.h"
#include "gfx/display_index.h"
#include "gfx/gl_renderer.h"
#include "gfx/image.h"
#include "gfx/image_sampler.h"
#include "gfx/paint.h"
#include "gfx/layer_ops.h"
#include "gfx/pixel_ops.h"
#include "gfx/paint_damage.h"
#include "gfx/svg.h"
#include "gfx/sw_raster.h"
#include "html/parser.h"
#include "layout/layout.h"
#include "media/media_types.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#if defined(BRWSR_HAS_GL) && !defined(_WIN32)
#include <GL/gl.h>
#include <dlfcn.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

void run_gfx_tests();
extern int g_gfx_pass, g_gfx_fail;
int g_gfx_pass = 0, g_gfx_fail = 0;
namespace { int g_not_tested = 0; } // groups of tests without the context that they need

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

#if defined(BRWSR_HAS_GL) && !defined(_WIN32)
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
#if defined(BRWSR_HAS_GL) && !defined(_WIN32)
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
#if defined(BRWSR_HAS_GL) && !defined(_WIN32)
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
    if (got && !res[0]) ++g_not_tested, std::printf("SKIP: GL comparison tests, no EGL software context available\n");
    g_gfx_pass += res[1];
    g_gfx_fail += res[2];
#else
    (void)fn;
    ++g_not_tested;
    std::printf("SKIP: GL comparison tests, requires a POSIX GL build\n");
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
    gp->stops = stops;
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

// Boxes of 100 x 100 in a row, each in 120
void test_background_blend_and_attachment() {
    Page p(R"HTML(<style>body{margin:0}div{width:100px;height:100px;float:left;margin:10px}</style>
        <div style="background:linear-gradient(90deg,#f00 50%,#00f 50%) #0f8;background-blend-mode:multiply"></div>
        <div style="background:linear-gradient(#888,#888) 0 0/100% 50% no-repeat,linear-gradient(90deg,#f00 50%,#00f 50%) #ff0;background-blend-mode:difference,screen"></div>
        <div style="background-blend-mode:multiply;background:linear-gradient(#f80,#f80) #08f"></div>
        <div style="background:linear-gradient(#f80,#f80);background-blend-mode:multiply"></div>)HTML");
    CHECK(p.is(30, 60, 0, 0, 0) && p.is(90, 60, 0, 0, 136));
    CHECK(p.is(150, 30, 119, 119, 136) && p.is(210, 30, 119, 119, 119) && p.is(150, 90, 255, 255, 0) && p.is(210, 90, 255, 255, 255));
    CHECK(p.is(300, 60, 0, 73, 0) && p.is(420, 60, 255, 136, 0));

    Page l(R"HTML(<style>body{margin:0}div{width:110px;height:100px;float:left;margin:5px;overflow:auto;scrollbar-width:none;background:linear-gradient(#f00 50%,#00f 50%) local}u{display:block;height:300px}</style>
        <div><u></u></div><div style="overflow:visible"><u></u></div><div style="background-attachment:scroll"><u></u></div>)HTML");
    CHECK(l.is(60, 90, 255, 0, 0) && l.is(180, 90, 0, 0, 255) && l.is(300, 90, 0, 0, 255));

    Page b(R"HTML(<style>body{margin:0}div{width:100px;height:100px;float:left;overflow:auto;scrollbar-color:#f00 #0f0}u{display:block;height:300px}</style>
        <div><u></u></div><div style="scrollbar-color:auto"><u></u></div>)HTML");
    CHECK(b.is(95, 20, 255, 0, 0) && b.is(95, 80, 0, 255, 0));
    CHECK(!b.is(195, 20, 255, 0, 0) && !b.is(195, 80, 0, 255, 0));
}

// Boxes of 100 x 80 in a row, each in 120 x 100
void test_clip_path_shapes() {
    Page p(R"HTML(<style>div{width:100px;height:80px;background:#0a0;float:left;margin:10px}</style>
        <div style="clip-path:path('M0 0H100V80H0ZM20 20V60H80V20Z')"></div><div style="clip-path:path(evenodd,'M0,0 h100 v80 h-100 z m20,20 h60 v40 h-60 z')"></div>
        <div style="clip-path:rect(10px 90px 70px 20px)"></div><div style="clip-path:xywh(10px 20px 50px 30px)"></div>
        <br style="clear:both"><div style="clip-path:inset(0 round 40px 0 0 0)"></div><div style="clip-path:inset(-10px);box-shadow:0 0 0 20px #00f"></div>
        <div style="clip-path:path('x')"></div><div style="clip-path:rect(50px 20px 10px 80px)"></div>)HTML");
    const auto green = [&](int x, int y) { return p.is(x, y, 0, 170, 0); };
    const auto white = [&](int x, int y) { return p.is(x, y, 255, 255, 255); };
    for (int x : {0, 120}) CHECK(green(x + 20, 50) && green(x + 60, 20) && green(x + 100, 80) && white(x + 60, 50) && white(x + 35, 35));
    CHECK(green(272, 22) && green(338, 78) && white(265, 50) && white(345, 50) && white(300, 15) && white(300, 85));
    CHECK(green(382, 32) && green(428, 58) && white(375, 45) && white(435, 45) && white(400, 25) && white(400, 65));
    CHECK(white(13, 113) && green(108, 112) && green(12, 188) && green(108, 188));
    CHECK(green(180, 150) && p.is(124, 150, 0, 0, 255) && white(180, 96));
    CHECK(green(255, 115) && green(345, 185));
    CHECK(white(375, 115) && white(420, 150) && white(465, 185));
}

// clip-path with every shape and box, on the elements of an <svg> and on boxes. The colours are those of Chromium in cells of 100 x 100, one
// letter for each square of 10: a dot is an edge
void test_clip_path_boxes() {
    static constexpr std::pair<const char*, const char*> kCells[] = {
        {R"_(<svg viewBox="0 0 80 80"><rect style="clip-path:path('M10 10h40v20h-20v20h-20z')" width="60" height="60" fill="#0a7"/></svg>)_",
         "           ggggg     ggggg     gg...     gg.       gg.                                              "},
        {R"_(<svg viewBox="0 0 80 80"><rect style="clip-path:circle(20px at 30px 30px)" width="60" height="60" fill="#0a7"/></svg>)_",
         "            .g.      .ggg.     ggggg     .gggg      .gg.                                            "},
        {R"_(<svg viewBox="0 0 80 80"><rect style="clip-path:inset(10px 20px 5px 0 round 8px)" width="60" height="60" fill="#0a7"/></svg>)_",
         "          .ggg.     ggggg     ggggg     ggggg     ggggg     .ggg.                                   "},
        {R"_(<svg viewBox="0 0 80 80"><rect style="clip-path:polygon(0 0,60px 0,30px 60px)" width="60" height="60" fill="#0a7"/></svg>)_",
         ".gggggg.  .ggggg.    .gggg.    .ggg.      .gg.      .g.        ..        .                          "},
        {R"_(<svg viewBox="0 0 80 80"><rect style="clip-path:ellipse(30px 15px)" width="60" height="60" fill="#0a7"/></svg>)_",
         "                    ..gggg.   ggggggg.  .gggggg.   .....                                            "},
        {R"_(<svg viewBox="0 0 80 80"><rect style="clip-path:circle(40%)" width="60" height="60" fill="#0a7"/></svg>)_",
         "   .       .ggg.     ggggg.   .ggggg.    ggggg.    .gggg      ...                                   "},
        {R"_(<svg viewBox="0 0 80 80"><rect style="clip-path:circle(20px) fill-box" width="60" height="60" fill="#0a7"/></svg>)_",
         "            .g.      .ggg.     ggggg     .gggg      .gg.                                            "},
        {R"_(<svg viewBox="0 0 80 80"><rect style="clip-path:inset(0) view-box" width="60" height="60" fill="#0a7"/></svg>)_",
         "ggggggg.  ggggggg.  ggggggg.  ggggggg.  ggggggg.  ggggggg.  ggggggg.  ........                      "},
        {R"_(<svg viewBox="0 0 80 80"><rect style="clip-path:path(evenodd,'M0 0h60v60h-60zM15 15h30v30h-30z')" width="60" height="60" fill="#0a7"/></svg>)_",
         "ggggggg.  ggggggg.  gg   .g.  gg   .g.  gg   .g.  gg....g.  ggggggg.  ........                      "},
        {R"_(<svg viewBox="0 0 80 80"><rect style="clip-path:shape(from 10px 10px, arc to 50px 10px of 20px cw, vline by 50%, smooth to left 60px with 20px 20px, close)" width="60" height="60" fill="#0a7"/></svg>)_",
         " .gggg     ggggg     ggggg    .ggggg    .g....    ..        .                                       "},
        {R"_(<svg viewBox="0 0 80 80"><g style="clip-path:path('M10 10h40v20h-20v20h-20z')"><rect width="60" height="60" fill="#c40"/><rect x="20" y="20" width="60" height="60" fill="#04c"/></g></svg>)_",
         "           rrrrr     r....     r....     r..       r..                                              "},
        {R"_(<svg viewBox="0 0 80 80"><g style="clip-path:circle(20px at 30px 30px)"><rect width="60" height="60" fill="#c40"/><rect x="20" y="20" width="60" height="60" fill="#04c"/></g></svg>)_",
         "            .r.      .....     r.bbb     ..bbb      .bb.                                            "},
        {R"_(<svg viewBox="0 0 80 80"><g style="clip-path:inset(10px 20px 5px 0 round 8px)"><rect width="60" height="60" fill="#c40"/><rect x="20" y="20" width="60" height="60" fill="#04c"/></g></svg>)_",
         "          .rrrrrr.  rr......  rr.bbbb.  rr.bbbb.  rr.bbbb.  rr.bbbb.  ...bbbb.    .bbbb.    .....   "},
        {R"_(<svg viewBox="0 0 80 80"><g style="clip-path:polygon(0 0,60px 0,30px 60px)"><rect width="60" height="60" fill="#c40"/><rect x="20" y="20" width="60" height="60" fill="#04c"/></g></svg>)_",
         ".rrrrrr.  .rrrrr.    ......    ..bb.      .bb.      .b.        ..        .                          "},
        {R"_(<svg viewBox="0 0 80 80"><g style="clip-path:ellipse(30px 15px)"><rect width="60" height="60" fill="#c40"/><rect x="20" y="20" width="60" height="60" fill="#04c"/></g></svg>)_",
         "                                ..bb..   ..bbbbb.  ..bbbbb.   ..bb..                                "},
        {R"_(<svg viewBox="0 0 80 80"><g style="clip-path:circle(40%)"><rect width="60" height="60" fill="#c40"/><rect x="20" y="20" width="60" height="60" fill="#04c"/></g></svg>)_",
         "            ..rr..   ........  ..bbbbb.  r.bbbbbb  r.bbbbbb  ..bbbbb.  ..bbbbb    ..bb.             "},
        {R"_(<svg viewBox="0 0 80 80"><g style="clip-path:circle(20px) fill-box"><rect width="60" height="60" fill="#c40"/><rect x="20" y="20" width="60" height="60" fill="#04c"/></g></svg>)_",
         "                        ..       bbbb     .bbbb.    .bbbb.     bbb.       ..                        "},
        {R"_(<svg viewBox="0 0 80 80"><g style="clip-path:inset(0) view-box"><rect width="60" height="60" fill="#c40"/><rect x="20" y="20" width="60" height="60" fill="#04c"/></g></svg>)_",
         "rrrrrrr.  rrrrrrr.  rr........rr.bbbbbbbrr.bbbbbbbrr.bbbbbbbrr.bbbbbbb...bbbbbbb  .bbbbbbb  .bbbbbbb"},
        {R"_(<svg viewBox="0 0 80 80"><g style="clip-path:path(evenodd,'M0 0h60v60h-60zM15 15h30v30h-30z')"><rect width="60" height="60" fill="#c40"/><rect x="20" y="20" width="60" height="60" fill="#04c"/></g></svg>)_",
         "rrrrrrr.  rrrrrrr.  rr   ...  rr   .b.  rr   .b.  rr....b.  rr.bbbb.  ........                      "},
        {R"_(<svg viewBox="0 0 80 80"><g style="clip-path:shape(from 10px 10px, arc to 50px 10px of 20px cw, vline by 50%, smooth to left 60px with 20px 20px, close)"><rect width="60" height="60" fill="#c40"/><rect x="20" y="20" width="60" height="60" fill="#04c"/></g></svg>)_",
         " .rrrr     rrrrr     r....    .r.bbb    .r.bbb    ..   .    .                                       "},
        {R"_(<svg viewBox="0 0 80 80"><rect clip-path="path('M10 10h40v20h-20v20h-20z')" x="20" y="10" width="40" height="50" fill="#808" stroke="#000" stroke-width="6"/></svg>)_",
         "                       .pppk     .pppk     .pp..     .pp       .pp                                  "},
        {R"_(<svg viewBox="0 0 80 80"><rect clip-path="circle(20px at 30px 30px)" x="20" y="10" width="40" height="50" fill="#808" stroke="#000" stroke-width="6"/></svg>)_",
         "                        .pp.     .pppk     .pppk     .pppk      .pp.                                "},
        {R"_(<svg viewBox="0 0 80 80"><rect clip-path="inset(10px 20px 5px 0 round 8px)" x="20" y="10" width="40" height="50" fill="#808" stroke="#000" stroke-width="6"/></svg>)_",
         "                      .pp       kpp.      kpp.      kpp.      .pp.                                  "},
        {R"_(<svg viewBox="0 0 80 80"><rect clip-path="polygon(0 0,60px 0,30px 60px)" x="20" y="10" width="40" height="50" fill="#808" stroke="#000" stroke-width="6"/></svg>)_",
         "            .....k     ppppk     .pppk      ppp.      .pp.       p.        ..                       "},
        {R"_(<svg viewBox="0 0 80 80"><rect clip-path="ellipse(30px 15px)" x="20" y="10" width="40" height="50" fill="#808" stroke="#000" stroke-width="6"/></svg>)_",
         "                       ....     kppppk    kppppk    .pppp.                                          "},
        {R"_(<svg viewBox="0 0 80 80"><rect clip-path="circle(40%)" x="20" y="10" width="40" height="50" fill="#808" stroke="#000" stroke-width="6"/></svg>)_",
         "                       .pp.     .pppp.    .pppp.    .pppp.     .pp.                                 "},
        {R"_(<svg viewBox="0 0 80 80"><rect clip-path="circle(20px) fill-box" x="20" y="10" width="40" height="50" fill="#808" stroke="#000" stroke-width="6"/></svg>)_",
         "                       .pp.     .pppp.    .pppp.    .pppp.     ....                                 "},
        {R"_(<svg viewBox="0 0 80 80"><rect clip-path="inset(0) view-box" x="20" y="10" width="40" height="50" fill="#808" stroke="#000" stroke-width="6"/></svg>)_",
         "            k....k    kppppk    kppppk    kppppk    kppppk    kppppk    kkkkkk                      "},
        {R"_(<svg viewBox="0 0 80 80"><rect clip-path="path(evenodd,'M0 0h60v60h-60zM15 15h30v30h-30z')" x="20" y="10" width="40" height="50" fill="#808" stroke="#000" stroke-width="6"/></svg>)_",
         "            k....k    kp....    kp   .    kp   .    kp   .    kp....    kkkkkk                      "},
        {R"_(<svg viewBox="0 0 80 80"><rect clip-path="shape(from 10px 10px, arc to 50px 10px of 20px cw, vline by 50%, smooth to left 60px with 20px 20px, close)" x="10" y="10" width="40" height="50" fill="#808" stroke="#000" stroke-width="6"/></svg>)_",
         "            .....     pppp.     pppp.    .pppp.    .p.  .    ..        .                            "},
        {R"_(<svg viewBox="0 0 80 80"><use href="#u" style="clip-path:circle(50%)" x="20"/></svg>)_",
         "   ...      .pppp.    .pppp.    .pppp.    .pppp.    .pppp.     .pp.                                 "},
        {R"_(<svg viewBox="0 0 80 80"><g transform="translate(20 10) scale(.5)" style="clip-path:inset(25% 0)"><rect width="80" height="80" fill="#0a7"/></g></svg>)_",
         "                      ......    .gggg.    .gggg.                                                    "},
        {R"_(<svg viewBox="0 0 80 80"><svg x="20" y="20" width="40" height="40" viewBox="0 0 10 10"><rect width="10" height="10" fill="#c40" style="clip-path:polygon(0 0,100% 0,0 100%) view-box"/></svg></svg>)_",
         "                      ......    .rrr.     .rr.      .r.       ..        .                           "},
        {R"_(<svg viewBox="0 0 80 80"><g style="clip-path:inset(10px)"><rect width="80" height="80" fill="#04c" style="clip-path:circle(50%)"/></g></svg>)_",
         "           .bbbbbb.  bbbbbbb.  bbbbbbb.  bbbbbbb.  bbbbbbb.  bbbbbbb.  bbbbbbb.  ........           "},
        {R"_(<svg viewBox="0 0 80 80"><defs><clipPath id="cp"><rect width="80" height="80" style="clip-path:circle(30px at 40px 40px)"/></clipPath></defs><g clip-path="url(#cp)"><rect width="80" height="80" fill="#0a7"/></g></svg>)_",
         "             ....     .gggg.   .gggggg.  .gggggg.  .gggggg.  .gggggg.   .gggg.     ....             "},
        {R"_(<svg viewBox="0 0 80 80"><g style="clip-path:circle(x)"><rect width="80" height="80" fill="#0a7"/></g></svg>)_",
         "gggggggggggggggggggggggggggggggggggggggggggggggggggggggggggggggggggggggggggggggggggggggggggggggggggg"},
        {R"_(<svg viewBox="0 0 80 80"><g style="clip-path:fill-box"><rect x="20" y="20" width="40" height="40" stroke-width="10" stroke="#000" fill="#808"/></g></svg>)_",
         "                      ......    .pppp.    .pppp.    .pppp.    .pppp.    ......                      "},
        {R"_(<svg viewBox="0 0 80 80"><g font-size="20" style="clip-path:inset(1em 0 0 1em)"><rect width="80" height="80" fill="#0a7"/></g></svg>)_",
         "                      ........  .ggggggg  .ggggggg  .ggggggg  .ggggggg  .ggggggg  .ggggggg  .ggggggg"},
        {R"_(<svg viewBox="0 0 80 80"><rect width="60" height="60" fill="#0a7" opacity=".999" style="clip-path:polygon(0 0)"/></svg>)_",
         "                                                                                                    "},
        {R"_(<svg viewBox="0 0 80 80"><line x1="10" y1="40" x2="70" y2="40" stroke="#000" stroke-width="40" style="clip-path:circle(40%)"/></svg>)_",
         "                       ...      .kkkk     .kkkk.    .kkkk.     kkkk       ..                        "},
        {R"_(<div style="clip-path:padding-box;"></div>)_",
         "                      gggggg    gbbbbg    gbbbbg    gbbbbg    gbbbbg    gggggg                      "},
        {R"_(<div style="clip-path:content-box;"></div>)_",
         "                                 bbbb      bbbb      bbbb      bbbb                                 "},
        {R"_(<div style="clip-path:margin-box;"></div>)_",
         "           kkkkkkkk  kggggggk  kgbbbbgk  kgbbbbgk  kgbbbbgk  kgbbbbgk  kggggggk  kkkkkkkk           "},
        {R"_(<div style="clip-path:circle(50%) content-box;"></div>)_",
         "                                 .bb.      bbbb      bbbb      .bb.                                 "},
        {R"_(<div style="clip-path:inset(0) padding-box;"></div>)_",
         "                      gggggg    gbbbbg    gbbbbg    gbbbbg    gbbbbg    gggggg                      "},
        {R"_(<div style="clip-path:polygon(0 0,100% 0,100% 100%) fill-box;"></div>)_",
         "                                 .bbb       .bb        .b         .                                 "},
        {R"_(<div style="clip-path:path('M0 0H100V80H0ZM20 20V60H80V20Z') margin-box;"></div>)_",
         "           kkkkkkkk  k      k  k      k  k      k  k      k  kgbbbbgk  kggggggk                     "},
        {R"_(<div style="clip-path:shape(evenodd from left top, hline to right, vline to bottom, hline to 0, close, move to 25% 25%, hline by 50%, vline by 50%, hline by -50%);"></div>)_",
         "           kkkkkkkk  kggggggk  kg    gk  kg    gk  kg    gk  kg    gk  kggggggk  kkkkkkkk           "},
        {R"_(<div style="clip-path:ellipse(farthest-side closest-side at 25% 25%);"></div>)_",
         "           kkkkk..   kgggggg.  kgbbbbg.  kgbb...                                                    "},
        {R"_(<div style="clip-path:circle(farthest-side at right 20px bottom 20px);"></div>)_",
         "              .kkkk   .gggggk   gbbbbgk  .gbbbbgk  kgbbbbgk  kgbbbbgk  kggggggk  kkkkkkkk           "},
        {R"_(<div style="clip-path:border-box;border-radius:30px"></div>)_",
         "            .kkkk.   ..gggg..  kgbbb.gk  kgbbbbgk  kgbbbbgk  kg.bb.gk  ..gggg..   .kkkk.            "},
        {R"_(<div style="clip-path:padding-box;border-radius:30px"></div>)_",
         "                      .gggg.    gbbb.g    gbbbbg    gbbbbg    g.bb.g    .gggg.                      "},
        {R"_(<div style="clip-path:content-box;border-radius:30px"></div>)_",
         "                                 bbb.      bbbb      bbbb      .bb.                                 "},
        {R"_(<div style="clip-path:margin-box;border-radius:30px"></div>)_",
         "            .kkkk.   ..gggg..  kgbbb.gk  kgbbbbgk  kgbbbbgk  kg.bb.gk  ..gggg..   .kkkk.            "},
        {R"_(<div style="clip-path:rect(min(10px,50%) max(50%,60px) 90% 0);"></div>)_",
         "                     kggggg    kgbbbb    kgbbbb    kgbbbb    kgbbbb    kggggg                       "},
        {R"_(<div style="clip-path:xywh(10px min(20px,5%) max(20px,50%) 50%);"></div>)_",
         "            ....      gggg      gbbb      gbbb      ....                                            "},
        {R"_(<div style="clip-path:inset(10px round 50%);"></div>)_",
         "                       .gg.     .bbbb.    gbbbbg    gbbbbg    .bbbb.     .gg.                       "},
        {R"_(<div style="clip-path:shape(from 50% 0, curve to 100% 50% with 100% 0, curve by -50% 50% with 0 25% / -25% 50% from start, smooth to 0 50%, line to 50% 0);"></div>)_",
         "              .kk.     .gggg.   .bbbbg.  .gbbbbgk  .gbbbbgk   .bbbbg.    .ggg.      .k.             "},
        {R"_(<div style="clip-path:shape(from 0 50%, arc to 100% 50% of 50% 25% large cw, arc by -50% 20px of 10px rotate 45deg);"></div>)_",
         "                                .bbb..   kgbb.  .  ..b.        ..                                   "},
        {R"_(<div style="clip-path:polygon(50% 50%);"></div>)_",
         "                                                                                                    "},
    };
    std::string html = R"(<style>svg,div{position:absolute;width:100px;height:100px;background:#fff}div{box-sizing:border-box;width:80px;height:80px;margin:10px;border:10px solid #000;padding:10px;background:#04c content-box #0a7}div{background:linear-gradient(#04c,#04c) content-box,#0a7}</style><svg width="0" height="0" style="width:0;height:0"><rect id="u" width="40" height="60" fill="#808"/></svg>)";
    for (size_t i = 0; i < std::size(kCells); ++i) {
        const std::string cell = kCells[i].first, place = "left:" + std::to_string(i % 10 * 100) + "px;top:" + std::to_string(i / 10 * 100) + "px;";
        const size_t at = cell.starts_with("<div") ? cell.find("style=\"") + 7 : 0;
        html += at ? cell.substr(0, at) + place + cell.substr(at) : "<svg style=\"" + place + "\"" + cell.substr(4);
    }
    Page p(html);
    for (size_t i = 0; i < std::size(kCells); ++i) {
        std::string seen = kCells[i].second;
        for (size_t k = 0; k < seen.size(); ++k) {
            if (seen[k] == '.') continue;
            const uint8_t* px = p.at(static_cast<int>(i % 10 * 100 + k % 10 * 10 + 5), static_cast<int>(i / 10 * 100 + k / 10 * 10 + 5));
            constexpr std::pair<char, std::array<int, 3>> kColors[] = {{' ', {255, 255, 255}}, {'g', {0, 170, 119}}, {'r', {204, 68, 0}}, {'b', {0, 68, 204}}, {'p', {136, 0, 136}}, {'k', {0, 0, 0}}};
            seen[k] = '?';
            for (const auto& [name, c] : kColors)
                if (std::abs(px[0] - c[0]) < 4 && std::abs(px[1] - c[1]) < 4 && std::abs(px[2] - c[2]) < 4) seen[k] = name;
        }
        if (seen != kCells[i].second) std::fprintf(stderr, "%s\n  want %s\n  got  %s\n", kCells[i].first, kCells[i].second, seen.c_str());
        CHECK(seen == kCells[i].second);
    }
}

void blur_bytes(uint8_t* px, int w, int h, int channels, float sigma_x, float sigma_y, bool extend) {
    CHECK(gfx::blur(gfx::Surface::memory(px, w, h, channels == 1 ? gfx::Format::A8 : gfx::Format::Rgba8), {sigma_x, sigma_y, extend ? gfx::Edge::Repeat : gfx::Edge::Zero}));
}

// Lines are blurred in batches: every channel, also of sizes that leave a part of a batch, is blurred as if alone.
void test_blur_batches() {
    for (const auto& [w, h] : {std::pair{1, 1}, {3, 5}, {17, 2}, {21, 19}, {64, 37}})
        for (float sigma : {0.8f, 3.0f, 30.0f})
            for (int channels : {1, 4}) {
                const size_t n = static_cast<size_t>(w * h), c = static_cast<size_t>(channels);
                std::vector<uint8_t> all(n * c);
                for (size_t i = 0; i < all.size(); ++i) all[i] = static_cast<uint8_t>((i * 2654435761u) >> 24);
                const auto src = all;
                blur_bytes(all.data(), w, h, channels, sigma, sigma, true);
                size_t wrong = 0;
                for (size_t k = 0; k < c; ++k) {
                    // one line at a time: rows, then columns as rows
                    std::vector<uint8_t> plane(n), turned(n);
                    for (size_t i = 0; i < n; ++i) plane[i] = src[i * c + k];
                    const size_t sw = static_cast<size_t>(w), sh = static_cast<size_t>(h);
                    for (size_t y = 0; y < sh; ++y) blur_bytes(&plane[y * sw], w, 1, 1, sigma, 0.0f, true);
                    for (size_t i = 0; i < n; ++i) turned[(i % sw) * sh + i / sw] = plane[i];
                    for (size_t x = 0; x < sw; ++x) blur_bytes(&turned[x * sh], h, 1, 1, sigma, 0.0f, true);
                    for (size_t i = 0; i < n; ++i)
                        wrong += turned[(i % sw) * sh + i / sw] != all[i * c + k];
                }
                CHECK(wrong == 0);
            }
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
        blur_bytes(px.data(), kN, kN, 4, sigma, sigma, true);
        CHECK(near_px(px.data(), 127, 127, 127, 1, "extended edges", 0, 0));
        CHECK(near_px(px.data() + px.size() - 4, 127, 127, 127, 1, "extended edges", kN - 1, kN - 1));
        px = edge(4);
        blur_bytes(px.data(), kN, kN, 4, sigma, sigma, false);
        CHECK(*std::max_element(px.begin(), px.end()) == 0);
        CHECK(gfx::blur_reach(sigma) > 100000 && gfx::blur_reach(sigma) < (1 << 30));
    }
    // Both methods agree with the exact Gaussian where one takes over from the other.
    for (bool extend : {true, false}) {
        for (float sigma : {3.99f * kN, 4.01f * kN}) {
            const auto src = edge(1);
            auto px = src;
            blur_bytes(px.data(), kN, kN, 1, sigma, 0.0f, extend);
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

// The length in blur() is the standard deviation for filter and backdrop-filter, here as Chromium draws an edge
void test_blur_strength() {
    for (const char* how : {"<div style=\"background:linear-gradient(90deg,#000 50%,#fff 50%);width:200px;height:200px\"><div style=\"height:200px;backdrop-filter:blur(10px)\"></div></div>",
                            "<div style=\"background:linear-gradient(90deg,#000 50%,#fff 50%);width:200px;height:200px;filter:blur(10px)\"></div>"}) {
        Page p(how);
        for (const auto& [x, v] : {std::pair{80, 5}, {90, 42}, {100, 133}, {110, 218}, {120, 251}}) CHECK(p.is(x, 100, v, v, v, 5));
    }
}

// All functions of backdrop-filter in their order, with the colours of Chromium
void test_backdrop_filters() {
    const struct { const char* filter; int left[3], right[3]; } cases[] = {
        {"saturate(180%) blur(4px)", {255, 26, 0}, {0, 108, 255}}, {"blur(4px) saturate(1.8)", {255, 26, 0}, {0, 108, 255}},
        {"brightness(.5)", {100, 25, 10}, {10, 50, 100}}, {"contrast(2)", {255, 0, 0}, {0, 73, 255}},
        {"invert(1)", {55, 205, 235}, {235, 155, 55}}, {"grayscale(1)", {80, 80, 80}, {90, 90, 90}},
        {"sepia(1) blur(4px)", {121, 107, 84}, {123, 109, 85}}, {"hue-rotate(90deg)", {20, 110, 0}, {200, 50, 160}},
        {"opacity(.5) invert(1)", {127, 127, 128}, {128, 127, 127}}, {"blur(4px) brightness(2) contrast(.5)", {191, 114, 84}, {84, 164, 191}},
        {"brightness(2) blur(4px) contrast(.5) blur(3px)", {191, 114, 84}, {84, 164, 191}}, {"brightness(1.5) saturate(0)", {110, 110, 110}, {132, 132, 132}},
        {"drop-shadow(4px 4px 2px red) invert(.2)", {171, 81, 63}, {63, 111, 171}},
        {"blur(0)", {200, 50, 20}, {20, 100, 200}}, {"none", {200, 50, 20}, {20, 100, 200}},
    };
    for (const auto& c : cases) {
        Page p(std::string("<div style=\"width:200px;height:120px;background:linear-gradient(90deg,#c83214 50%,#1464c8 50%)\">"
                           "<div id=f style=\"margin-left:30px;width:140px;height:120px;backdrop-filter:") + c.filter + "\"></div></div>");
        const bool right = p.is(60, 60, c.left[0], c.left[1], c.left[2], 3) && p.is(140, 60, c.right[0], c.right[1], c.right[2], 3);
        if (!right) std::fprintf(stderr, "  backdrop-filter: %s\n", c.filter);
        CHECK(right);
        CHECK(p.is(15, 60, 200, 50, 20) && p.is(185, 60, 20, 100, 200));
    }
    Page p("<div id=f style='backdrop-filter:blur(2px) saturate(180%)'></div>");
    std::string out;
    CHECK(p.b.js_engine().eval("const c = getComputedStyle(f), r = [c.backdropFilter];"
                               "const a = f.animate({backdropFilter: ['blur(2px) invert(0)', 'blur(6px) invert(1)']}, 1000); a.pause(); a.currentTime = 500; r.push(c.backdropFilter); a.cancel();"
                               "f.style.backdropFilter = 'none'; r.push(c.backdropFilter); r.join()", &out));
    CHECK(out == "blur(2px) saturate(1.8),blur(4px) invert(0.5),none");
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
        bd.op = DrawOp::Backdrop;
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

    // The third length of drop-shadow() is the sigma, not twice as much as for box-shadow
    Page d(R"HTML(<div style="position:absolute;left:40px;top:40px;width:60px;height:60px;background:#1060c8;filter:drop-shadow(20px 20px 8px #000)"></div>)HTML");
    CHECK(d.is(114, 90, 61, 61, 61, 4) && d.is(126, 90, 204, 204, 204, 4));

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

// Planes that are turned away, and what they do to shapes, pictures, clips and layers
void test_gl_perspective(Both& t) {
    DisplayList dl;
    const Mat4 turned = Mat4::perspective(400) * Mat4::rotate(0, 1, 0, 0.9), tilted = Mat4::perspective(300) * Mat4::rotate(1, 0, 0, -1.0);
    DisplayList::push_transform_into(dl.cmds, Planar(turned.around(110, 110, 0)), {10, 10, 200, 200});
    DisplayList::fill_rect_into(dl.cmds, {10, 10, 200, 200}, Color::rgb(200, 40, 40));
    DisplayList::fill_rect_into(dl.cmds, {30, 30, 100, 60}, Color::rgb(40, 200, 40), 16.0f);
    dl.cmds.push_back(image_cmd({40, 110, 140, 80}, make_image(14, 8, [](int x, int y) { return (x / 2 + y / 2) % 2 ? Color::rgb(20, 20, 220) : Color::rgb(240, 240, 20); })));
    DisplayList::pop_transform_into(dl.cmds);
    DisplayList::push_transform_into(dl.cmds, Planar(tilted.around(420, 110, 0)), {320, 10, 200, 200});
    dl.cmds.push_back(gradient_cmd({320, 10, 200, 200}, GpuGradientKind::Linear, {{Color::rgb(230, 60, 20), 0.0f}, {Color::rgb(10, 200, 240), 1.0f}}, 320, 10, 520, 210));
    dl.cmds.push_back(layer_cmd(0.5f, BlendMode::Normal));
    DisplayList::fill_rect_into(dl.cmds, {360, 50, 80, 80}, Color::black());
    DisplayList::pop_layer_into(dl.cmds);
    DisplayList::pop_transform_into(dl.cmds);
    // One that reaches behind the viewer
    DisplayList::push_transform_into(dl.cmds, Planar((Mat4::perspective(100) * Mat4::rotate(1, 0, 0, 1.2)).around(320, 300, 0)), {220, 240, 200, 300});
    DisplayList::fill_rect_into(dl.cmds, {220, 240, 200, 300}, Color::rgb(90, 90, 200));
    DisplayList::pop_transform_into(dl.cmds);
    t.draw(dl);
    CHECK(t.is(138, 64, 200, 40, 40) && t.is(5, 110, 255, 255, 255) && t.is(320, 400, 90, 90, 200));
    // Only edges differ: the software renderer smooths them
    auto even = [&](const uint8_t* px, int cx, int cy) {
        for (int k = 0; k < 3; ++k) {
            int lo = 255, hi = 0;
            for (int y = std::max(0, cy - 2); y <= std::min(kGlH - 1, cy + 2); ++y) for (int x = std::max(0, cx - 2); x <= std::min(kGlW - 1, cx + 2); ++x) {
                lo = std::min<int>(lo, t.at(px, x, y)[k]);
                hi = std::max<int>(hi, t.at(px, x, y)[k]);
            }
            if (hi - lo > 24) return false;
        }
        return true;
    };
    size_t other = 0;
    for (int y = 0; y < kGlH; ++y) for (int x = 0; x < kGlW; ++x) {
        int d = 0;
        for (int k = 0; k < 3; ++k) d = std::max(d, std::abs(t.at(t.sw.pixels(), x, y)[k] - t.at(t.gl_px.data(), x, y)[k]));
        other += d > 12 && even(t.gl_px.data(), x, y);
    }
    if (other) std::fprintf(stderr, "  %zu pixels differ\n", other);
    CHECK(other == 0);
}

// A page painted in narrow bands looks like the page painted at once.
void test_band_independence() {
    constexpr int W = 240, H = 900, kBand = 37;
    DisplayList dl;
    dl.content_height = H;
    FilterOp blur, shadow;
    blur.amount = 24.0f;
    shadow.kind = FilterOp::Kind::DropShadow;
    shadow.amount = 6.0f;
    shadow.dx = 9.0f;
    shadow.dy = -30.0f;
    shadow.color = Color::black();
    dl.cmds.push_back(layer_cmd(1.0f, BlendMode::Normal, {blur}));
    dl.fill_rect({20, 100, 100, 200}, Color::black());
    dl.fill_rect({90, 330, 90, 60}, Color::rgb(200, 0, 0));
    DisplayList::pop_layer_into(dl.cmds);
    dl.cmds.push_back(layer_cmd(1.0f, BlendMode::Normal, {shadow}));
    dl.fill_rect({30, 500, 80, 40}, Color::rgb(0, 0, 255));
    DisplayList::pop_layer_into(dl.cmds);
    const float c = 0.3f * std::cos(0.2f), n = 0.3f * std::sin(0.2f), m[6] = {c, n, -n, c, 60, 600};
    DisplayList::push_transform_into(dl.cmds, m);
    for (int i = 0; i < 30; ++i) dl.fill_rect({0, i * 25.0f, 400, 11}, Color::black());
    DisplayList::pop_transform_into(dl.cmds);

    FontEngine fonts;
    std::vector<uint8_t> whole(static_cast<size_t>(W) * H * 4u), band(static_cast<size_t>(W) * kBand * 4u);
    SoftwareRenderer::render_band(dl, &fonts, whole.data(), W, H, 0.0f);
    int worst[3] = {0, 0, 0}; // blur, shadow, transform
    for (int y0 = 0; y0 + kBand <= H; y0 += kBand) {
        SoftwareRenderer::render_band(dl, &fonts, band.data(), W, kBand, static_cast<float>(y0));
        for (size_t i = 0; i < band.size(); ++i) {
            const size_t at = static_cast<size_t>(y0) * W * 4u + i;
            const int y = static_cast<int>(at / (W * 4u));
            int& w = worst[y < 460 ? 0 : y < 580 ? 1 : 2];
            w = std::max(w, std::abs(whole[at] - band[i]));
        }
    }
    if (worst[0] > 2 || worst[1] > 2 || worst[2] > 2)
        std::fprintf(stderr, "  bands differ by up to %d (blur), %d (shadow), %d (transform)\n", worst[0], worst[1], worst[2]);
    CHECK(worst[0] <= 2);
    CHECK(worst[1] <= 2);
    CHECK(worst[2] <= 2);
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

// An image that only a later style asks for; on real pages as soon as the element comes into view
void test_late_background() {
    const std::string image = "url(data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAoAAAAKCAYAAACNMs+9AAAAGUlEQVR4nGP4z8DwHx1jEfqPVXRUIe0UAgAvJ8c55JULYQAAAABJRU5ErkJggg==)";
    Page p("<style>div{height:20px;background-color:#0f0}#a[v]{background-image:" + image + "}#b[v]::before{content:'';display:block;height:20px;background:" + image + "}#c[v]{mask:" + image + ";background:#000}</style><div id=a></div><div id=b></div><div id=c></div>");
    CHECK(p.is(1, 1, 0, 255, 0) && p.is(1, 21, 0, 255, 0) && p.is(1, 41, 0, 255, 0));
    for (const char* id : {"a", "b", "c"}) {
        std::string out, err;
        CHECK(p.b.js_engine().eval("document.getElementById('" + std::string(id) + "').setAttribute('v', '')", &out, &err));
        p.b.update();
    }
    p.b.render_software();
    CHECK(p.is(1, 1, 255, 0, 0) && p.is(7, 1, 0, 0, 255) && p.is(1, 21, 255, 0, 0) && p.is(7, 21, 0, 0, 255) && p.is(1, 41, 0, 0, 0));
}

// Clip paths set by a style attribute; the long ID does not fit into a short string.
void test_svg_clip_from_style() {
    Page p("<svg width=300 height=100 style=\"display:block\">"
           "<clipPath id=\"identifier-too-long-for-a-short-string\"><rect width=50 height=100 /></clipPath>"
           "<rect width=100 height=100 fill=blue style=\"clip-path:url(#identifier-too-long-for-a-short-string)\"/>"
           "<clipPath id=c><rect x=100 width=50 height=100 /></clipPath>"
           "<rect x=100 width=100 height=100 fill=red style=\"clip-path:url(#c)\"/></svg>");
    CHECK(p.is(25, 50, 0, 0, 255) && p.is(75, 50, 255, 255, 255));
    CHECK(p.is(125, 50, 255, 0, 0) && p.is(175, 50, 255, 255, 255));
}

// The body of an inline SVG of 300 x 100 px at the top left of a white page.
Page svg_page(const std::string& body) {
    return Page("<svg width=300 height=100 style=\"display:block\">" + body + "</svg>");
}

void test_svg_clip_box() {
    Page p = svg_page("<clipPath id=b clipPathUnits=objectBoundingBox><rect x=0.5 width=0.5 height=1 /></clipPath>"
                      "<rect x=100 width=100 height=100 fill=red clip-path=\"url(#b)\"/>");
    CHECK(p.is(125, 50, 255, 255, 255) && p.is(175, 50, 255, 0, 0));
}

void test_svg_mask() {
    Page p = svg_page("<defs><mask id=m><rect width=30 height=100 fill=white /><rect x=30 width=30 height=100 fill=#808080 />"
                      "<rect x=60 width=20 height=100 fill=black /></mask>"
                      "<mask id=a style=\"mask-type:alpha\"><rect x=100 width=50 height=100 fill=black /></mask>"
                      "<mask id=u maskContentUnits=objectBoundingBox><rect width=0.5 height=1 fill=white /></mask>"
                      "<mask id=self><rect width=300 height=100 fill=white mask=\"url(#self)\"/></mask></defs>"
                      "<rect width=90 height=100 fill=blue mask=\"url(#m)\"/>"
                      "<rect x=100 width=90 height=100 fill=red mask=\"url(#a)\"/>"
                      "<g mask=\"url(#u)\"><rect x=200 width=40 height=100 fill=lime /></g>"
                      "<rect x=250 width=40 height=100 mask=\"url(#self)\"/>");
    CHECK(p.is(15, 50, 0, 0, 255) && p.is(45, 50, 127, 127, 255, 2));
    CHECK(p.is(70, 50, 255, 255, 255) && p.is(85, 50, 255, 255, 255));
    CHECK(p.is(125, 50, 255, 0, 0) && p.is(170, 50, 255, 255, 255));
    CHECK(p.is(210, 50, 0, 255, 0) && p.is(230, 50, 255, 255, 255));
    // An element and its child can use the same mask.
    Page n = svg_page("<mask id=m maskUnits=userSpaceOnUse x=0 y=0 width=300 height=100><rect width=50 height=100 fill=white /></mask>"
                      "<g mask=\"url(#m)\"><rect width=100 height=100 fill=blue mask=\"url(#m)\"/></g>");
    CHECK(n.is(25, 50, 0, 0, 255) && n.is(75, 50, 255, 255, 255));
    // The mask covers a tenth more than the shape and nothing beyond.
    Page r = svg_page("<mask id=m><rect width=300 height=100 fill=white /></mask>"
                      "<rect x=100 y=20 width=50 height=50 fill=blue stroke=blue stroke-width=20 mask=\"url(#m)\"/>");
    CHECK(r.is(97, 50, 0, 0, 255) && r.is(92, 50, 255, 255, 255));
}

void test_svg_pattern() {
    Page p = svg_page("<defs><pattern id=p width=10 height=10 patternUnits=userSpaceOnUse><rect width=5 height=10 fill=red /></pattern>"
                      "<pattern id=q href=\"#p\" patternTransform=\"scale(2)\"/>"
                      "<pattern id=o width=0.5 height=0.5><rect width=20 height=20 fill=blue /></pattern>"
                      "<pattern id=v width=20 height=20 patternUnits=userSpaceOnUse viewBox=\"0 0 2 2\"><rect width=1 height=1 fill=lime /></pattern>"
                      "<pattern id=self width=9 height=9 patternUnits=userSpaceOnUse><rect width=9 height=9 fill=\"url(#self)\"/></pattern></defs>"
                      "<rect width=50 height=50 fill=\"url(#p)\"/><rect y=50 width=60 height=50 fill=\"url(#q)\"/>"
                      "<rect x=100 width=80 height=80 fill=\"url(#o)\"/><rect x=200 width=40 height=40 fill=\"url(#v)\"/>"
                      "<line x1=200 x2=300 y1=70 y2=70 stroke=\"url(#p)\" stroke-width=20 /><rect x=250 width=40 height=40 fill=\"url(#self)\"/>");
    CHECK(p.is(2, 20, 255, 0, 0) && p.is(7, 20, 255, 255, 255) && p.is(42, 20, 255, 0, 0));
    CHECK(p.is(5, 70, 255, 0, 0) && p.is(15, 70, 255, 255, 255) && p.is(25, 70, 255, 0, 0));
    CHECK(p.is(110, 10, 0, 0, 255) && p.is(130, 10, 255, 255, 255) && p.is(150, 50, 0, 0, 255) && p.is(150, 30, 255, 255, 255));
    CHECK(p.is(205, 5, 0, 255, 0) && p.is(215, 5, 255, 255, 255) && p.is(225, 25, 0, 255, 0));
    CHECK(p.is(202, 70, 255, 0, 0) && p.is(207, 70, 255, 255, 255));
    CHECK(p.is(270, 20, 255, 255, 255));
}

// Chromium's values over #406040
void test_svg_filter_primitives() {
    struct Case { const char *region, *filter; float scale; std::vector<std::array<int, 5>> at; };
    const std::vector<Case> cases{
        {"color-interpolation-filters=sRGB", "<feTurbulence baseFrequency='.05' numOctaves=3 />", 1.0f, {{40, 40, 62, 93, 63}, {50, 50, 62, 95, 70}}},
        {"color-interpolation-filters=sRGB", "<feTurbulence type=fractalNoise baseFrequency='.05 .1' numOctaves=2 seed=5 />", 1.0f, {{20, 20, 99, 109, 90}, {50, 50, 85, 115, 92}}},
        {"", "<feTurbulence type=fractalNoise baseFrequency='.8' numOctaves=3 stitchTiles=stitch />", 1.0f, {{40, 40, 106, 132, 124}, {50, 50, 143, 130, 134}}},
        {"color-interpolation-filters=sRGB x=0 y=0 width=1 height=1", "<feTurbulence type=fractalNoise baseFrequency='.033' stitchTiles=stitch x=10 y=10 width=50 height=50 result=t /><feTile/>", 1.0f, {{20, 20, 84, 96, 89}, {40, 40, 86, 132, 95}}},
        {"color-interpolation-filters=sRGB", "<feFlood flood-color=red x=10 y=10 width=10 height=10 /><feOffset x=5 y=5 width=20 height=20 /><feTile/>", 1.0f, {{50, 50, 255, 0, 0}, {40, 40, 64, 96, 64}}},
        {"color-interpolation-filters=sRGB", "<feConvolveMatrix order=3 kernelMatrix='1 2 1 0 0 0 -1 -2 -1' preserveAlpha=true />", 1.0f, {{20, 20, 0, 0, 0}, {60, 37, 0, 0, 0}}},
        {"color-interpolation-filters=sRGB", "<feConvolveMatrix order='5 1' kernelMatrix='1 1 1 1 1' edgeMode=none />", 1.0f, {{20, 20, 192, 48, 16}, {66, 45, 52, 86, 163}}},
        {"color-interpolation-filters=sRGB", "<feConvolveMatrix order=3 kernelMatrix='1 0 0 0 0 0 0 0 1' divisor=1 bias='.2' targetX=0 targetY=2 edgeMode=wrap />", 1.0f, {{20, 20, 255, 147, 83}, {66, 45, 155, 223, 255}}},
        {"", "<feConvolveMatrix order=3 kernelMatrix='0 -1 0 -1 5 -1 0 -1 0'/>", 1.0f, {{20, 20, 192, 50, 13}, {50, 50, 53, 86, 163}}},
        {"color-interpolation-filters=sRGB", "<feConvolveMatrix order=3 kernelMatrix='1 2'/>", 1.0f, {{20, 20, 64, 96, 64}}},
        {"color-interpolation-filters=sRGB", "<feTurbulence baseFrequency='.03' numOctaves=2 result=n /><feDisplacementMap in=SourceGraphic in2=n scale=30 xChannelSelector=R yChannelSelector=G />", 1.0f, {{20, 20, 64, 96, 64}, {40, 40, 192, 48, 16}}},
        {"", "<feFlood flood-color='rgb(255,128,0)' result=n /><feDisplacementMap in=SourceGraphic in2=n scale=20 xChannelSelector=R yChannelSelector=B />", 1.0f, {{40, 40, 192, 50, 13}, {66, 45, 64, 96, 64}}},
        {"color-interpolation-filters=sRGB", "<feGaussianBlur in=SourceAlpha stdDeviation=3 /><feDiffuseLighting surfaceScale=5 lighting-color='#ffcc88'><feDistantLight azimuth=225 elevation=45 /></feDiffuseLighting>", 1.0f, {{20, 20, 182, 145, 97}, {40, 40, 180, 144, 96}}},
        {"color-interpolation-filters=sRGB", "<feGaussianBlur in=SourceAlpha stdDeviation=3 /><feSpecularLighting surfaceScale=5 specularConstant=1 specularExponent=20 lighting-color='#fff'><fePointLight x=-20 y=-20 z=60 /></feSpecularLighting>", 1.0f, {{20, 20, 102, 127, 102}, {50, 50, 73, 104, 73}}},
        {"color-interpolation-filters=sRGB", "<feDiffuseLighting in=SourceAlpha surfaceScale=2 diffuseConstant=1.5><feSpotLight x=50 y=50 z=40 pointsAtX=50 pointsAtY=50 pointsAtZ=0 specularExponent=4 limitingConeAngle=35 /></feDiffuseLighting>", 1.0f, {{40, 40, 255, 255, 255}, {66, 45, 241, 241, 241}}},
        {"", "<feSpecularLighting in=SourceAlpha surfaceScale=3 specularExponent=8 lighting-color=yellow><feDistantLight azimuth=45 elevation=30 /></feSpecularLighting>", 1.0f, {{20, 20, 125, 147, 44}}},
        {"color-interpolation-filters=sRGB", "<feDiffuseLighting in=SourceAlpha surfaceScale=2 />", 1.0f, {{20, 20, 64, 96, 64}}},
        {"color-interpolation-filters=sRGB", "<feGaussianBlur in=SourceAlpha stdDeviation=3 /><feDiffuseLighting surfaceScale=5><fePointLight x=10 y=10 z=20 /></feDiffuseLighting>", 0.5f, {{20, 20, 83, 83, 83}}},
        {"color-interpolation-filters=sRGB", "<feConvolveMatrix order=0 kernelMatrix='1'/>", 1.0f, {{20, 20, 64, 96, 64}}},
        {"color-interpolation-filters=sRGB", "<feTurbulence baseFrequency='-1' />", 1.0f, {{20, 20, 64, 96, 64}}},
        {"color-interpolation-filters=sRGB", "<feTurbulence baseFrequency='0' type=fractalNoise />", 1.0f, {{20, 20, 96, 112, 96}}},
    };
    const std::string shapes = "<rect x=10 y=10 width=60 height=60 rx=12 fill='#c03010'/><circle cx=60 cy=60 r=25 fill='#1060c8' fill-opacity='.8'/>";
    for (const Case& c : cases) {
        // The noise has a surface without a margin
        const std::string shape = std::string_view(c.filter).starts_with("<feTurb") && std::string_view(c.filter).find("Displace") == std::string_view::npos ? "<rect width=100 height=100 />" : shapes;
        Page p(std::string("<div style='background:#406040'><svg width=100 height=100 style='display:block'><filter id=f ") + c.region + ">" + c.filter +
               "</filter><g transform='scale(" + std::to_string(c.scale) + ")'><g filter='url(#f)'>" + shape + "</g></g></svg></div>", 120, 120);
        for (const auto& [x, y, r, g, b] : c.at) CHECK(p.is(x, y, r, g, b, 4));
    }
}

void test_svg_filter_image() {
    const std::string picture = "data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='40' height='20'%3E%3Crect width='40' height='20' fill='%23f80'/%3E%3Crect width='20' height='10' fill='%2308f'/%3E%3C/svg%3E";
    const auto page = [&](const std::string& attrs, const std::string& more = {}) {
        return Page("<svg width=100 height=100 style='display:block'><defs><g id=e><rect x=5 y=5 width=30 height=20 fill=lime /></g></defs><filter id=f x=0 y=0 width=1 height=1 color-interpolation-filters=sRGB><feImage " +
                    attrs + "/>" + more + "</filter><rect width=100 height=100 fill=red filter='url(#f)'/></svg>", 120, 120);
    };
    Page fit = page("href=\"" + picture + "\""), part = page("href=\"" + picture + "\" x=20 y=20 width=30 height=30 preserveAspectRatio=none");
    CHECK(fit.is(50, 20, 255, 255, 255) && fit.is(20, 35, 0, 136, 255) && fit.is(80, 35, 255, 136, 0) && fit.is(50, 80, 255, 255, 255));
    CHECK(part.is(25, 25, 0, 136, 255) && part.is(45, 45, 255, 136, 0) && part.is(55, 45, 255, 255, 255) && part.is(15, 15, 255, 255, 255));
    // An element, from the corner of the subregion on
    Page own = page("href='#e' x=20 y=20 width=30 height=30"), none = page("href='#x'"), loop = page("href='#e'", "</filter><filter id=g><feImage href='#h'/></filter><g id=h filter='url(#g)'><rect width=9 height=9 /></g><filter>");
    CHECK(own.is(30, 30, 0, 255, 0) && own.is(49, 44, 0, 255, 0) && own.is(51, 30, 255, 255, 255) && own.is(22, 22, 255, 255, 255));
    CHECK(none.is(50, 50, 255, 255, 255) && loop.is(10, 10, 0, 255, 0));
}

void test_svg_marker() {
    Page p = svg_page("<defs><marker id=a markerWidth=6 markerHeight=6 refX=3 refY=3><rect width=6 height=6 fill=red /></marker>"
                      "<marker id=t markerWidth=20 markerHeight=20 refX=0 refY=5 orient=auto markerUnits=userSpaceOnUse>"
                      "<rect width=20 height=10 fill=blue /></marker>"
                      "<marker id=r markerWidth=20 markerHeight=20 refY=5 orient=auto-start-reverse markerUnits=userSpaceOnUse>"
                      "<rect width=20 height=10 fill=lime /></marker></defs>"
                      "<path d=\"M20 50 L60 50 L60 90\" fill=none stroke=black stroke-width=2 marker-start=\"url(#a)\" marker-mid=\"url(#a)\"/>"
                      "<path d=\"M120 20 L120 60\" stroke=black style=\"marker-end:url(#t)\"/>"
                      "<line x1=200 y1=50 x2=240 y2=50 stroke=black marker-start=\"url(#r)\"/>");
    CHECK(p.is(16, 46, 255, 0, 0) && p.is(56, 46, 255, 0, 0) && p.is(66, 46, 255, 255, 255)); // 6 x 6 times the stroke width
    CHECK(p.is(56, 88, 255, 255, 255)); // no marker at the end
    CHECK(p.is(117, 75, 0, 0, 255) && p.is(123, 75, 0, 0, 255) && p.is(130, 62, 255, 255, 255)); // turned down
    CHECK(p.is(185, 47, 0, 255, 0) && p.is(205, 47, 255, 255, 255)); // points away from the line
}

void test_svg_filter() {
    Page p = svg_page("<defs><filter id=b x=-1 y=-1 width=3 height=3><feGaussianBlur stdDeviation=5 /></filter>"
                      "<filter id=s x=-1 y=-1 width=3 height=3><feOffset in=SourceAlpha dx=20 dy=10 result=o /><feFlood flood-color=lime />"
                      "<feComposite in2=o operator=in /><feMerge><feMergeNode /><feMergeNode in=SourceGraphic /></feMerge></filter>"
                      "<filter id=m color-interpolation-filters=sRGB><feColorMatrix values=\"0 1 0 0 0  1 0 0 0 0  0 0 1 0 0  0 0 0 1 0\"/></filter>"
                      "<filter id=x><feFlood flood-color=red /><feNothing /></filter></defs>"
                      "<rect x=30 y=30 width=40 height=40 fill=black filter=\"url(#b)\"/>"
                      "<rect x=110 y=30 width=30 height=30 fill=blue filter=\"url(#s)\"/>"
                      "<rect x=200 y=20 width=30 height=30 fill=red filter=\"url(#m)\"/>"
                      "<rect x=250 y=20 width=30 height=30 fill=blue filter=\"url(#x)\"/>");
    for (int x : {20, 25, 30, 35, 40}) {
        const double cover = 0.5 * std::erfc((30.0 - (x + 0.5)) / (5.0 * std::sqrt(2.0))) - 0.5 * std::erfc((70.0 - (x + 0.5)) / (5.0 * std::sqrt(2.0)));
        CHECK(std::abs(p.at(x, 50)[0] - 255.0 * (1.0 - cover)) <= 5.0);
    }
    CHECK(p.is(115, 35, 0, 0, 255) && p.is(150, 60, 0, 255, 0) && p.is(150, 32, 255, 255, 255));
    CHECK(p.is(215, 35, 0, 255, 0));
    CHECK(p.is(265, 35, 255, 0, 0)); // without the unknown primitive
    // Linear light keeps dark colours through a blend, and results that nobody uses take no memory
    Page dark = svg_page("<filter id=f><feFlood flood-opacity=0 result=n /><feBlend in=SourceGraphic in2=n /></filter><rect width=90 height=90 fill='#141414' filter='url(#f)'/>");
    CHECK(dark.is(50, 50, 20, 20, 20, 1));
    Page modes = svg_page("<filter id=f><feFlood flood-opacity=0 result=n /><feBlend in=SourceGraphic in2=n mode=screen /></filter><rect width=90 height=90 fill='#141414' filter='url(#f)'/>"
                          "<filter id=g color-interpolation-filters=sRGB><feFlood flood-color='#cccccc' /><feBlend in2=SourceGraphic mode=soft-light /></filter><rect x=100 width=90 height=90 fill='#666666' filter='url(#g)'/>"
                          "<filter id=h color-interpolation-filters=sRGB><feComponentTransfer><feFuncR type=gamma exponent=2 /><feFuncG type=table tableValues='.2 .6'/><feFuncB type=gamma amplitude=.5 exponent=0 offset=.1 /></feComponentTransfer></filter>"
                          "<rect x=200 width=90 height=90 fill='#808080' filter='url(#h)'/>");
    CHECK(modes.is(50, 50, 20, 20, 20, 1) && modes.is(150, 50, 138, 138, 138, 1) && modes.is(250, 50, 64, 102, 153, 1));
    std::string many = "<svg width=900 height=800 style='display:block'><filter id=f x=0 y=0 width=1 height=1>";
    for (int i = 0; i < 40; ++i) many += "<feOffset in=SourceGraphic dx=1 result=r" + std::to_string(i) + " />";
    Page unused(many + "<feFlood flood-color=lime /></filter><rect width=900 height=800 fill=red filter='url(#f)'/></svg>", 900, 800);
    CHECK(unused.is(400, 400, 0, 255, 0));
    // Opacity applies to the filtered result.
    Page o = svg_page("<filter id=s x=-1 y=-1 width=3 height=3><feDropShadow dx=10 dy=0 stdDeviation=0 flood-color=red /></filter>"
                      "<rect x=30 y=30 width=40 height=40 fill=blue opacity=0.5 filter=\"url(#s)\"/>");
    CHECK(o.is(50, 50, 127, 127, 255, 2) && o.is(75, 50, 255, 127, 127, 2));
}

// Filter functions on the elements of an <svg>, in their own units; the pixels are those of Chromium
void test_svg_filter_functions() {
    Page p(R"_(<style>svg{display:block}.g{filter:drop-shadow(10px 0 0 lime)}.v{--f:grayscale(1);filter:var(--f)}</style>
        <svg width=600 height=300 viewBox="0 0 300 150"><defs><filter id=o x=-1 y=-1 width=3 height=3><feOffset dx=10 dy=0 /></filter></defs>
        <rect x=20 y=20 width=20 height=20 style="filter:blur(4px)"/>
        <rect x=60 y=20 width=20 height=20 fill=blue filter="drop-shadow(5px 10px red)"/>
        <rect x=100 y=20 width=20 height=20 fill=red class=v />
        <rect x=140 y=20 width=20 height=20 fill=blue style="filter:url(#o) drop-shadow(0 15px 0 red)"/>
        <g class=g><rect x=200 y=20 width=20 height=20 fill=red /><rect x=200 y=50 width=20 height=20 fill=blue /></g>
        <rect width=20 height=20 fill=blue transform="translate(280 20) rotate(90)" style="filter:drop-shadow(25px 0 red)"/>
        <g color=purple><rect x=20 y=80 width=20 height=20 fill=blue opacity=.5 style="filter:drop-shadow(10px 0)"/></g>
        <rect x=60 y=80 width=20 height=20 fill=#804020 style="filter:brightness(2) invert(1)"/>
        <rect x=100 y=80 width=20 height=20 fill=red style="filter:bogus(1)"/>
        <rect x=140 y=80 width=20 height=20 fill=red style="filter:url(#none) hue-rotate(90deg)"/>
        <rect x=200 y=80 width=20 height=20 fill=red clip-path="inset(0 0 10px 0)" style="filter:drop-shadow(0 -10px blue)"/></svg>)_");
    const struct { int x, y, r, g, b; } is[] = {
        {40, 60, 121, 121, 121}, {36, 60, 171, 171, 171}, {60, 60, 0, 0, 0}, {30, 60, 227, 227, 227}, // blur() of 8 pixels
        {135, 45, 0, 0, 255}, {165, 95, 255, 0, 0}, {165, 65, 255, 0, 0}, {220, 60, 54, 54, 54},
        {320, 60, 0, 0, 255}, {320, 95, 255, 0, 0}, {320, 115, 255, 255, 255},
        {430, 60, 255, 0, 0}, {450, 60, 0, 255, 0}, {450, 120, 0, 255, 0},
        {540, 60, 0, 0, 255}, {540, 110, 255, 0, 0}, {540, 135, 255, 255, 255}, // turned with the element
        {60, 180, 126, 126, 255}, {90, 180, 191, 126, 191}, {140, 180, 0, 127, 191}, {220, 180, 255, 0, 0}, {300, 180, 0, 91, 0},
        {420, 170, 255, 0, 0}, {420, 185, 255, 255, 255}, {420, 145, 255, 255, 255},
    };
    for (const auto& e : is) CHECK(p.is(e.x, e.y, e.r, e.g, e.b, 4));
}

// CSS Masking 1, 6.1: pictures, gradients and <mask>s together on elements in an <svg>. As in Chromium
void test_svg_mask_pictures() {
    Page p(R"_(<style>svg,img{position:absolute;left:0;top:0;--p:url(data:image/svg+xml,%3Csvg%20xmlns=%22http://www.w3.org/2000/svg%22%20width=%2230%22%20height=%2240%22%3E%3Crect%20width=%2215%22%20height=%2240%22%20fill=%22lime%22/%3E%3C/svg%3E)}</style>
<svg width=800 height=300><defs><mask id=m><rect width=800 height=30 fill="#fff" /></mask></defs>
<g transform="translate(0,0)"><rect x=10 y=10 width=60 height=40 fill="#00f" style="mask-image:var(--p)"/></g>
<g transform="translate(100,0)"><rect x=10 y=10 width=60 height=40 fill="#00f" style="mask:var(--p) 10px 10px/20px 20px no-repeat"/></g>
<g transform="translate(200,0)"><rect x=10 y=10 width=60 height=40 fill="#00f" style="mask-image:url(data:image/png;base64,AAAA)"/></g>
<g transform="translate(300,0)"><rect x=10 y=10 width=60 height=40 fill="#00f" style="mask-image:var(--p);mask-mode:luminance"/></g>
<g transform="translate(400,0)"><rect x=10 y=10 width=60 height=40 fill="#00f" style="mask-image:linear-gradient(90deg,#000 30px,transparent 30px),var(--p);mask-size:auto,20px 20px;mask-repeat:repeat,no-repeat;mask-position:0 0,40px 0"/></g>
<g transform="translate(500,0)"><rect x=10 y=10 width=60 height=40 fill="#00f" style="mask-image:var(--p),linear-gradient(#000,#000);mask-size:20px 20px,auto;mask-composite:exclude"/></g>
<g transform="translate(0,100)"><rect x=10 y=10 width=60 height=40 fill="#00f" style="mask-image:url(#nothing)"/></g>
<g transform="translate(100,100)"><rect x=10 y=10 width=60 height=40 fill="#00f" style="mask-image:url(#nothing),var(--p);mask-composite:intersect"/></g>
<g transform="translate(200,100)"><rect x=10 y=10 width=60 height=40 fill="#00f" style="mask-image:url(#m),var(--p);mask-composite:intersect"/></g>
<g transform="translate(300,100)"><rect x=10 y=10 width=60 height=40 fill="#00f" style="mask-image:var(--p),url(#m);mask-composite:exclude"/></g>
<g transform="translate(400,100)"><rect x=10 y=10 width=60 height=40 fill="#00f" style="mask-image:url(#m),url(#nothing)"/></g>
<rect x=510 y=110 width=60 height=40 fill="#00f" mask="url(data:image/svg+xml,%3Csvg%20xmlns=%22http://www.w3.org/2000/svg%22%20width=%2230%22%20height=%2240%22%3E%3Crect%20width=%2215%22%20height=%2240%22%20fill=%22lime%22/%3E%3C/svg%3E)"/>
<g style="mask:var(--p) center/contain no-repeat" transform="translate(0 200) scale(2)"><rect x=5 y=5 width=30 height=20 fill="#00f"/><circle cx=35 cy=15 r=5 fill="#0a0" /></g>
</svg><svg width=60 height=40 style="left:110px;top:210px;mask-image:var(--p)"><rect width=60 height=40 fill="#00f"/></svg><img style="left:210px;top:210px" src="data:image/svg+xml,%3Csvg%20xmlns=%22http://www.w3.org/2000/svg%22%20width=%2260%22%20height=%2240%22%3E%3Crect%20width=%2260%22%20height=%2240%22%20fill=%22blue%22%20style=%22mask-image:url%28data:image/svg%2Bxml%2C%253Csvg%2520xmlns=%2522http://www.w3.org/2000/svg%2522%2520width=%252230%2522%2520height=%252240%2522%253E%253Crect%2520width=%252215%2522%2520height=%252240%2522%2520fill=%2522lime%2522/%253E%253C/svg%253E%29%22/%3E%3C/svg%3E">)_");
    const int red[6][24] = { // in the cells of 100 x 100, at two heights
        {0, 255, 0, 255, 255, 255, 255, 255, 255, 255, 255, 255, 73, 255, 73, 255, 0, 0, 255, 255, 255, 255, 0, 0},
        {0, 255, 0, 255, 255, 255, 255, 255, 255, 255, 255, 255, 73, 255, 73, 255, 0, 0, 255, 255, 255, 255, 0, 0},
        {0, 0, 0, 0, 0, 255, 0, 255, 0, 255, 0, 255, 255, 0, 255, 0, 0, 0, 0, 0, 0, 255, 0, 255},
        {0, 0, 0, 0, 0, 255, 0, 255, 255, 255, 255, 255, 0, 255, 0, 255, 255, 255, 255, 255, 0, 255, 0, 255},
        {255, 0, 255, 255, 0, 255, 0, 255, 0, 255, 0, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255},
        {255, 0, 255, 255, 0, 255, 0, 255, 0, 255, 0, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255}};
    for (int row = 0; row < 6; ++row)
        for (int i = 0; i < 24; ++i) CHECK(p.is(i / 4 * 100 + std::array{14, 32, 46, 62}[static_cast<size_t>(i % 4)], row / 2 * 100 + (row % 2 ? 42 : 18), red[row][i], red[row][i], 255));
}

// The effects of a <foreignObject>, by attributes and by rules, once each. As in Chromium
void test_foreign_effects() {
    Page p(R"_(<style>body{margin:0}svg{position:absolute;top:0}p{margin:0;height:40px;background:#00f}</style>
<svg width=90 height=60 style="left:0"><foreignObject opacity=".5" width=40 height=40><p></p></foreignObject></svg>
<svg width=90 height=60 style="left:100px"><foreignObject style="opacity:.5" width=40 height=40><p></p></foreignObject></svg>
<svg width=90 height=60 style="left:200px"><defs><mask id=half><rect width=10 height=40 fill="#fff"/></mask><clipPath id=c><rect width=20 height=40 /></clipPath><filter id=i><feColorMatrix type="saturate" values="0"/></filter></defs><foreignObject clip-path="url(#c)" width=40 height=40><p></p></foreignObject></svg>
<svg width=90 height=60 style="left:300px"><foreignObject filter="url(#i)" width=40 height=40><p></p></foreignObject></svg>
<svg width=90 height=60 style="left:400px"><foreignObject style="filter:url(#i)" width=40 height=40><p></p></foreignObject></svg>
<svg width=90 height=60 style="left:500px"><foreignObject mask="url(#half)" width=40 height=40><p></p></foreignObject></svg>
<svg width=90 height=60 style="left:600px"><foreignObject display="none" width=40 height=40><p></p></foreignObject></svg>
<svg width=90 height=60 style="left:700px"><foreignObject visibility="hidden" width=40 height=40><p></p></foreignObject></svg>
<svg width=90 height=60 style="left:800px"><foreignObject transform="translate(20 10)" width=40 height=40 color="#0a0"><p style="background:currentcolor"></p></foreignObject></svg>
<svg width=90 height=60 style="left:900px"><foreignObject style="transform:translate(20px,10px)" width=40 height=40><p></p></foreignObject></svg>
<svg width=90 height=60 style="left:1000px"><foreignObject opacity=".5" width=40 height=40><p></p></foreignObject><rect x=10 y=10 width=10 height=10 /></svg>
<svg width=90 height=60 style="left:1100px"><foreignObject style="clip-path:url(#c)" width=40 height=40><p></p></foreignObject></svg>
<style>.o{opacity:.5}.g{filter:url(#i);transform:translate(10px)}@keyframes k{from,to{opacity:.5}}</style>
<svg width=90 height=60 style="left:0;top:100px"><foreignObject class=o width=40 height=40><p></p></foreignObject></svg>
<svg width=90 height=60 style="left:100px;top:100px"><foreignObject class=g width=40 height=40><p></p></foreignObject></svg>
<svg width=90 height=60 style="left:300px;top:100px"><foreignObject style="animation:k 100s linear" width=40 height=40><p></p></foreignObject></svg>
<svg width=90 height=60 style="left:500px;top:100px"><foreignObject style="mix-blend-mode:multiply;mask:linear-gradient(90deg,#000 50%,transparent 50%)" width=40 height=40><p></p></foreignObject></svg>)_", 1265);
    const struct { int x, y, r, g, b; } is[] = {
        {20, 20, 127, 127, 255}, {120, 20, 127, 127, 255}, {210, 20, 0, 0, 255}, {230, 20, 255, 255, 255}, {320, 20, 76, 76, 76}, {420, 20, 76, 76, 76},
        {505, 20, 0, 0, 255}, {520, 20, 255, 255, 255}, {620, 20, 255, 255, 255}, {720, 20, 255, 255, 255}, {810, 20, 255, 255, 255}, {840, 30, 0, 170, 0},
        {905, 5, 255, 255, 255}, {940, 30, 0, 0, 255}, {1015, 15, 0, 0, 0}, {1030, 30, 127, 127, 255}, {1110, 20, 0, 0, 255}, {1130, 20, 255, 255, 255},
        {20, 120, 127, 127, 255}, {105, 120, 255, 255, 255}, {130, 120, 76, 76, 76}, {320, 120, 127, 127, 255}, {510, 120, 0, 0, 255}, {530, 120, 255, 255, 255}};
    for (const auto& c : is) CHECK(p.is(c.x, c.y, c.r, c.g, c.b));
}

// CSS Masking 1, 4: the reference boxes of masks in an <svg> and elsewhere. As in Chromium
void test_mask_boxes() {
    Page p(R"_(<style>svg{position:absolute;top:10px}svg *{mask-image:linear-gradient(#000,#000);mask-size:50% 50%;mask-repeat:no-repeat;stroke:#0a0;stroke-width:10;fill:#00f}</style>
<svg width=80 height=80 viewBox="0 0 40 40" style="left:10px"><rect x=10 y=10 width=20 height=20 style="mask-origin:fill-box" /></svg>
<svg width=80 height=80 viewBox="0 0 40 40" style="left:110px"><rect x=10 y=10 width=20 height=20 style="mask-origin:stroke-box" /></svg>
<svg width=80 height=80 viewBox="0 0 40 40" style="left:210px"><rect x=10 y=10 width=20 height=20 style="mask-origin:view-box" /></svg>
<svg width=80 height=80 viewBox="0 0 40 40" style="left:310px"><rect x=10 y=10 width=20 height=20 style="mask-origin:content-box" /></svg>
<svg width=80 height=80 viewBox="0 0 40 40" style="left:410px"><rect x=10 y=10 width=20 height=20 style="mask-size:auto;mask-clip:fill-box" /></svg>
<svg width=80 height=80 viewBox="0 0 40 40" style="left:510px"><rect x=10 y=10 width=20 height=20 style="mask-size:auto;mask-repeat:repeat;mask-clip:view-box" /></svg>
<svg width=80 height=80 viewBox="5 5 40 40" style="left:610px"><rect x=10 y=10 width=20 height=20 style="mask-origin:view-box" /></svg>
<div style="position:absolute;left:710px;top:10px;width:30px;height:30px;padding:10px;border:10px solid #0a0;background:#00f;mask:linear-gradient(#000,#000) fill-box no-repeat"></div>
<div style="position:absolute;left:810px;top:10px;width:30px;height:30px;padding:10px;border:10px solid #0a0;background:#00f;background-clip:fill-box;mask:linear-gradient(#000,#000) 0 0/50% 50% view-box no-repeat"></div>)_", 1265);
    const struct { int x, y, r, g, b; } is[] = {
        {25, 25, 255, 255, 255}, {35, 35, 0, 170, 0}, {45, 45, 0, 0, 255}, {55, 55, 255, 255, 255}, {115, 25, 255, 255, 255}, {125, 25, 0, 170, 0},
        {145, 45, 0, 0, 255}, {155, 45, 255, 255, 255}, {215, 25, 255, 255, 255}, {245, 45, 0, 0, 255}, {255, 45, 255, 255, 255}, {335, 35, 0, 170, 0},
        {355, 45, 255, 255, 255}, {425, 50, 255, 255, 255}, {435, 50, 0, 170, 0}, {450, 50, 0, 0, 255}, {475, 50, 255, 255, 255}, {525, 25, 0, 170, 0},
        {550, 50, 0, 0, 255}, {585, 50, 255, 255, 255}, {605, 15, 255, 255, 255}, {615, 15, 0, 170, 0}, {635, 35, 0, 0, 255}, {645, 35, 255, 255, 255},
        {720, 30, 255, 255, 255}, {745, 45, 0, 0, 255}, {765, 45, 255, 255, 255}, {815, 15, 0, 170, 0}, {840, 40, 0, 0, 255}, {850, 40, 255, 255, 255}};
    for (const auto& c : is) CHECK(p.is(c.x, c.y, c.r, c.g, c.b));
}

// Shapes that come after a <foreignObject> are over its boxes
void test_foreign_under_shapes() {
    Page p(R"_(<svg width=200 height=100 style="position:absolute;left:0;top:0"><foreignObject x=10 y=10 width=60 height=60><div style="height:60px;background:#0c0"></div></foreignObject>
        <g><circle cx=70 cy=70 r=20 fill="#00f"/></g><foreignObject x=80 y=60 width=60 height=20><div style="height:20px;background:#fc0"></div></foreignObject></svg>)_");
    CHECK(p.is(20, 20, 0, 204, 0) && p.is(64, 64, 0, 0, 255) && p.is(75, 75, 0, 0, 255) && p.is(85, 70, 255, 204, 0) && p.is(120, 70, 255, 204, 0));
}

// Filter Effects 1, 5: filter: url(#id) on boxes. The colours are those of Chromium 140
void test_filter_references() {
    Page p(R"_(<!DOCTYPE html><style>body{margin:0;background:#fff}.b{position:absolute;width:60px;height:40px;background:#c04020}</style>
<svg width="0" height="0" style="position:absolute"><defs>
<filter id="gray"><feColorMatrix type="saturate" values="0"/></filter>
<filter id="blur"><feGaussianBlur stdDeviation="4"/></filter>
<filter id="off" x="-50%" y="-50%" width="200%" height="200%" color-interpolation-filters="sRGB"><feOffset dx="20" dy="10" result="o"/><feFlood flood-color="#0000ff"/><feComposite in2="o" operator="in" result="s"/><feMerge><feMergeNode in="s"/><feMergeNode in="SourceGraphic"/></feMerge></filter>
<filter id="duo" color-interpolation-filters="sRGB"><feColorMatrix values=".33 .33 .33 0 0 .33 .33 .33 0 0 .33 .33 .33 0 0 0 0 0 1 0"/><feComponentTransfer><feFuncR type="table" tableValues="0.1 1"/><feFuncG type="table" tableValues="0 .8"/><feFuncB type="table" tableValues=".4 .2"/></feComponentTransfer></filter>
<filter id="flood" x="0" y="0" width="1" height="1"><feFlood flood-color="#00ff00"/></filter>
<filter id="user" filterUnits="userSpaceOnUse" x="10" y="10" width="30" height="20"><feOffset/></filter>
<filter id="goo" color-interpolation-filters="sRGB"><feGaussianBlur stdDeviation="5" result="b"/><feColorMatrix in="b" values="1 0 0 0 0 0 1 0 0 0 0 0 1 0 0 0 0 0 19 -9"/></filter>
<filter id="none"></filter>
<filter id="disp" color-interpolation-filters="sRGB"><feFlood flood-color="rgb(255,128,0)"/><feDisplacementMap in="SourceGraphic" scale="20" xChannelSelector="R" yChannelSelector="G"/></filter>
</defs></svg>
<div class=b style="left:10px;top:10px;filter:url(#gray)"></div>
<div class=b style="left:110px;top:10px;filter:url('#blur')"></div>
<div class=b style="left:210px;top:10px;filter:url(#off)"></div>
<div class=b style="left:310px;top:10px;filter:url(#duo)"></div>
<div class=b style="left:410px;top:10px;background:none;filter:url(#flood)"></div>
<div class=b style="left:510px;top:10px;filter:url(#user)"></div>
<div class=b style="left:10px;top:110px;background:none;filter:url(#goo)"><i class=b style="left:0;width:25px;height:30px;border-radius:12px"></i><i class=b style="left:30px;width:25px;height:30px;border-radius:12px"></i></div>
<div class=b style="left:110px;top:110px;filter:url(#nothing)"></div>
<div class=b style="left:210px;top:110px;filter:url(#none)"></div>
<div class=b style="left:310px;top:110px;filter:url(#off) blur(2px)"></div>
<div class=b style="left:410px;top:110px;filter:invert(1) url(#gray)"></div>
<div class=b style="left:510px;top:110px;filter:url(#disp)"></div>
<div class=b style="left:10px;top:210px"></div><div class=b style="left:30px;top:220px;background:none;backdrop-filter:url(#gray)"></div>
<div class=b style="left:110px;top:210px;filter:url(#off);transform:scale(1.5) rotate(20deg);transform-origin:0 0"></div>
<div class=b style="left:210px;top:210px;opacity:.5;filter:url(#off)"></div>
<div class=b style="left:310px;top:210px;filter:url(#off);clip-path:inset(0 -10px -5px 0)"></div>
<svg class=b style="left:410px;top:210px;filter:url(#off)"><circle cx="30" cy="20" r="15" fill="#ff0"/></svg>
<svg class=b style="left:510px;top:210px" filter="url(#gray)"><circle cx="30" cy="20" r="15" fill="#ff0"/></svg>
<div id=t class=b style="left:10px;top:310px;filter:url(#gray)"></div>
<div style="position:absolute;left:110px;top:310px;filter:url(#gray);font:20px/24px sans-serif;color:#c00">Some red text</div>)_");
    const struct { int x, y, r, g, b; } is[] = {
        {40, 30, 108, 108, 108}, {110, 30, 220, 151, 133}, {140, 12, 209, 117, 97}, {240, 30, 192, 64, 32},
        {280, 55, 0, 0, 255}, {340, 30, 111, 76, 83}, {440, 30, 0, 255, 0}, {515, 30, 255, 255, 255},
        {535, 30, 192, 64, 32}, {37, 125, 191, 64, 32}, {37, 112, 255, 255, 255}, {140, 130, 192, 64, 32},
        {240, 130, 192, 64, 32}, {380, 140, 0, 0, 255}, {440, 130, 176, 176, 176}, {506, 130, 192, 64, 32},
        {565, 130, 255, 255, 255}, {20, 220, 192, 64, 32}, {50, 240, 108, 108, 108}, {50, 255, 255, 255, 255},
        {150, 250, 192, 64, 32}, {190, 290, 0, 0, 255}, {240, 230, 223, 159, 143}, {280, 255, 127, 127, 255},
        {375, 240, 0, 0, 255}, {384, 240, 255, 255, 255}, {340, 253, 0, 0, 255}, {340, 257, 255, 255, 255},
        {440, 230, 255, 255, 0}, {415, 215, 192, 64, 32}, {480, 255, 0, 0, 255}, {540, 230, 247, 247, 247},
        {515, 215, 108, 108, 108}, {40, 330, 108, 108, 108},
    };
    for (const auto& e : is) {
        const bool same = p.is(e.x, e.y, e.r, e.g, e.b, 4);
        CHECK(same);
        if (!same) std::printf("  at %d %d\n", e.x, e.y);
    }
    std::string got, err;
    p.b.js_engine().eval("document.querySelector('#gray feColorMatrix').setAttribute('values', '1'); t.style.filter = 'url(\"#flood\")';"
                         "getComputedStyle(t).filter", &got, &err);
    CHECK(got == "url(\"#flood\")");
    p.b.render_software();
    CHECK(p.is(40, 30, 192, 64, 32, 4) && p.is(50, 240, 192, 64, 32, 4) && p.is(40, 330, 0, 255, 0, 4));
}

// clip-path: url(#id) on boxes, drawn and hit as by Chromium
// SVG 2, 15.6; the answers are those of Chromium 140
void test_svg_hits() {
    Page p(R"_(<style>body{margin:0}svg{display:block;position:absolute}#css *{pointer-events:stroke}</style>
<svg width=0 height=0><defs><clipPath id=c><circle cx=50 cy=50 r=30 /></clipPath><clipPath id=cb clipPathUnits=objectBoundingBox><rect width=.5 height=1 /></clipPath><symbol id=sy viewBox="0 0 10 10"><rect id=in width=20 height=5 /></symbol><g id=gg><rect width=40 height=40 /></g></defs></svg>
<svg id=s1 width=200 height=100 viewBox="0 0 100 50"><rect id=a width=50 height=50 /><path id=b d="M10 10h30v30h-30z M20 20h10v10h-10z" fill-rule=evenodd fill=red /><circle id=ci cx=75 cy=25 r=20 fill=none stroke=red stroke-width=6 /></svg>
<svg id=s2 style="left:200px" width=200 height=100><g id=g2 clip-path="url(#c)"><rect id=c1 width=100 height=100 /></g><rect id=c2 x=100 width=100 height=100 clip-path="url(#cb)" /></svg>
<svg id=s3 style="left:400px" width=200 height=100><use id=u1 href="#sy" width=100 height=100 /><use id=u2 href="#gg" x=110 y=10 /><line id=l x1=150 y1=90 x2=200 y2=90 stroke=red stroke-width=10 /></svg>
<svg id=s4 style="left:600px" width=200 height=100><rect id=n1 width=40 height=40 pointer-events=none /><rect id=n2 x=50 width=40 height=40 visibility=hidden /><rect id=n3 x=100 width=40 height=40 visibility=hidden pointer-events=all /><rect id=n4 x=150 width=40 height=40 fill=none pointer-events=all /><g id=n5 pointer-events=bounding-box><rect id=n6 y=50 width=20 height=20 /><rect id=n7 x=60 y=80 width=20 height=20 /></g><rect id=n8 x=100 y=50 width=40 height=40 fill=none /><rect id=n9 x=150 y=50 width=40 height=40 fill=transparent /></svg>
<svg id=s5 style="left:800px;pointer-events:none" width=200 height=100><rect id=p1 width=50 height=50 /><rect id=p2 x=50 width=50 height=50 pointer-events=auto /></svg>
<svg id=s6 style="left:0;top:100px" width=200 height=100><text id=t x=10 y=50 font-size=40 font-family=monospace>A<tspan id=ts>BC</tspan></text><svg id=ne x=100 y=0 width=50 height=50><rect id=ner width=100 height=100 /></svg><rect id=op x=150 y=50 width=50 height=50 opacity=0 /><rect id=sh x=150 y=0 width=40 height=40 style="clip-path:inset(0 20px 0 0)" /></svg>
<svg id=s7 style="left:200px;top:100px;overflow:visible" width=100 height=100><rect id=o1 x=80 width=60 height=40 /><g transform="rotate(45 50 50)"><rect id=ro x=30 y=30 width=40 height=40 /></g></svg>
<svg id=css style="left:400px;top:100px" width=100 height=100><rect id=q1 width=50 height=50 stroke=red stroke-width=10 /><rect id=q2 x=50 y=50 width=50 height=50 display=none /></svg>
<svg id=s8 style="left:600px;top:100px;width:100px;height:100px;transform:scale(2);transform-origin:0 0" viewBox="0 0 10 10"><path id=tr d="M0 0L10 0L0 10z" /></svg>
<a id=lk href="#x" style="position:absolute;left:900px;top:100px"><svg id=s9 width=50 height=50 style="position:static"><path id=pa d="M0 0h25v50h-25z"/></svg></a>
)_", 1280, 400);
    p.b.js_engine().eval(R"_(document.getElementById('out').textContent=(()=>{const P=[[10,10],[30,30],[50,50],[120,50],[150,50],[199,2],[210,10],[250,50],[310,50],[370,50],[420,20],[420,70],[520,30],[570,90],[570,80],[610,10],[660,10],[710,10],[760,10],[605,55],[650,60],[665,90],[710,60],[760,60],[810,10],[860,10],[950,10],[20,140],[45,140],[130,120],[130,160],[160,160],[160,120],[180,120],[310,120],[330,120],[345,120],[250,125],[222,122],[420,120],[402,120],[453,120],[480,180],[650,120],[780,280],[905,110],[940,110]];
return P.map(([x,y])=>{const e=document.elementFromPoint(x,y);return x+','+y+':'+(e.id||e.tagName)}).join(' ')+'\n'+[[60,60],[250,50],[520,30],[45,140],[650,60]].map(([x,y])=>document.elementsFromPoint(x,y).map(e=>e.id||e.tagName).join('>')).join(' | ')})())_");
    CHECK(p.out() ==
          "10,10:a 30,30:b 50,50:a 120,50:s1 150,50:s1 199,2:s1 210,10:s2 250,50:c1 310,50:c2 370,50:s2 420,20:u1 420,70:s3 520,30:u2 570,90:l 570,80:s3 610,10:s4 660,10:s4 710,10:n3 "
          "760,10:n4 605,55:n6 650,60:n5 665,90:n7 710,60:s4 760,60:n9 810,10:HTML 860,10:p2 950,10:HTML 20,140:t 45,140:ts 130,120:ner 130,160:s6 160,160:op 160,120:sh 180,120:s6 "
          "310,120:o1 330,120:o1 345,120:HTML 250,125:ro 222,122:s7 420,120:css 402,120:q1 453,120:q1 480,180:css 650,120:tr 780,280:s8 905,110:pa 940,110:s9\n"
          "b>a>s1>HTML | c1>s2>HTML | u2>s3>HTML | ts>s6>HTML | n5>s4>HTML");
    // What is hit follows a change of the picture
    p.b.js_engine().eval("document.getElementById('a').setAttribute('width',5);const e=document.elementFromPoint(50,50);document.getElementById('out').textContent=e.id");
    CHECK(p.out() == "s1");
}

void test_clip_path_references() {
    Page p(R"_(<style>body{margin:0;position:relative}div.b{position:absolute;width:80px;height:80px;background:blue}div.b i{display:block;width:120px;height:20px;background:red}</style>
<svg width=0 height=0 style="position:absolute"><defs>
<clipPath id=bb clipPathUnits=objectBoundingBox><circle cx=.5 cy=.5 r=.5 /></clipPath>
<clipPath id=us><rect width=40 height=200 /><rect x=60 width=100 height=10 /></clipPath>
<clipPath id=em></clipPath>
<clipPath id=tr transform="translate(20 20)"><path d="M0 0H40V40H0z M10 10H30V30H10z" clip-rule=evenodd /></clipPath>
<clipPath id=cc clip-path="url(#us)"><rect width=80 height=40 /></clipPath>
<mask id=mm><rect width=80 height=80 fill=white /></mask></defs></svg>
<svg style="display:none"><clipPath id=dn><rect width=40 height=40 /></clipPath></svg>
<div class=b style="left:0;top:0;clip-path:url(#bb)"><i></i></div>
<div class=b style="left:150px;top:0;clip-path:url(#us)"><i></i></div>
<div class=b style="left:300px;top:0;clip-path:url(#em)"><i></i></div>
<div class=b style="left:450px;top:0;clip-path:url(#nothing)"><i></i></div>
<div class=b style="left:600px;top:0;clip-path:url(#tr)"><i></i></div>
<div class=b style="left:750px;top:0;clip-path:url(#cc)"><i></i></div>
<div class=b style="left:900px;top:0;clip-path:url(#mm)"><i></i></div>
<div class=b style="left:1050px;top:0;clip-path:url(#dn)"><i></i></div>
<div class=b style="left:0;top:150px;clip-path:url(#us);opacity:.5;filter:drop-shadow(0 30px lime)"><i></i></div>
<div class=b style="left:150px;top:150px;border:10px solid green;padding:10px;clip-path:url(#bb)"><i></i></div>
<div class=b style="left:300px;top:150px;clip-path:url(#us);transform:scale(1.5);transform-origin:0 0"><i></i></div>
<div class=b style="left:450px;top:150px;clip-path:url(#us);mask:linear-gradient(#000 50%,transparent 50%)"><i></i></div>
<svg width=80 height=80 style="position:absolute;left:600px;top:150px;clip-path:url(#us)"><rect width=80 height=80 fill=blue /></svg>
<svg width=80 height=80 viewBox="0 0 40 40" clip-path="url(#us)" style="position:absolute;left:750px;top:150px"><rect width=80 height=80 fill=blue /></svg>
<div class=b style="left:900px;top:150px;clip-path:url(#us) content-box;padding:10px"><i></i></div>)_", 1280, 400);
    const struct { int x, y, r, g, b; } is[] = {
        {5, 5, 255, 255, 255}, {40, 10, 255, 0, 0}, {40, 40, 0, 0, 255}, {76, 50, 0, 0, 255}, {155, 10, 255, 0, 0}, {170, 70, 0, 0, 255},
        {200, 5, 255, 255, 255}, {215, 5, 255, 0, 0}, {215, 15, 255, 255, 255}, {260, 5, 255, 0, 0}, {330, 40, 255, 255, 255}, {560, 10, 255, 0, 0},
        {525, 70, 0, 0, 255}, {605, 5, 255, 255, 255}, {625, 40, 0, 0, 255}, {640, 40, 255, 255, 255}, {755, 30, 0, 0, 255}, {755, 50, 255, 255, 255},
        {820, 5, 255, 0, 0}, {1015, 10, 255, 0, 0}, {975, 70, 0, 0, 255}, {1165, 10, 255, 0, 0}, {5, 155, 255, 127, 127}, {5, 200, 127, 127, 255},
        {5, 250, 127, 255, 127}, {50, 250, 255, 255, 255}, {70, 155, 255, 127, 127}, {155, 155, 255, 255, 255}, {210, 155, 0, 128, 0}, {200, 210, 0, 0, 255},
        {310, 260, 0, 0, 255}, {370, 200, 255, 255, 255}, {400, 155, 255, 0, 0}, {400, 170, 255, 255, 255}, {455, 160, 255, 0, 0}, {455, 200, 255, 255, 255},
        {520, 155, 255, 0, 0}, {610, 220, 0, 0, 255}, {650, 200, 255, 255, 255}, {670, 155, 0, 0, 255}, {760, 220, 0, 0, 255}, {790, 200, 255, 255, 255},
        {815, 155, 0, 0, 255}, {1020, 170, 255, 0, 0}, {990, 240, 0, 0, 255},
    };
    for (const auto& e : is) CHECK(p.is(e.x, e.y, e.r, e.g, e.b, 2));
    p.b.js_engine().eval(R"_(var o=[];for(const [x,y] of [[2,2],[40,40],[152,2],[200,40],[215,5],[200,5],[300,40],[490,40],[640,40],[1100,60],[650,200]])
        {const e=document.elementFromPoint(x,y);o.push(e.tagName=='HTML'?'-':e.tagName=='BODY'?'-':e.tagName[0].toLowerCase())}document.getElementById('out').textContent=o.join(''))_");
    CHECK(p.out() == "-di-i--d-d-");
}

// Gradients as the mask of elements of an <svg>; the pixels are those of Chromium
void test_svg_gradient_masks() {
    Page p(R"_(<svg width=600 height=400 viewBox="0 0 300 200" style="display:block">
        <rect x=20 y=20 width=40 height=40 fill=red style="mask:linear-gradient(to right,#000 50%,transparent 50%)"/>
        <rect x=80 y=20 width=40 height=40 fill=red style="-webkit-mask-image:linear-gradient(to bottom,#000 50%,transparent 50%)"/>
        <g style="mask:linear-gradient(#000,#000) 0 0/10px 10px no-repeat"><rect x=140 y=20 width=40 height=40 fill=red /></g>
        <rect x=200 y=20 width=40 height=40 fill=red stroke=blue stroke-width=10 style="mask:linear-gradient(#000,#000) content-box"/>
        <rect x=260 y=20 width=30 height=40 fill=red style="mask:url(#nomask)"/></svg>)_");
    const struct { int x, y, r, g, b; } is[] = {
        {45, 60, 255, 0, 0}, {75, 110, 255, 0, 0}, {85, 60, 255, 255, 255}, {170, 45, 255, 0, 0}, {230, 75, 255, 0, 0}, {200, 85, 255, 255, 255},
        {290, 50, 255, 0, 0}, {305, 50, 255, 255, 255}, {290, 65, 255, 255, 255},
        {403, 80, 0, 0, 255}, {440, 80, 255, 0, 0}, {395, 80, 255, 255, 255}, {440, 45, 0, 0, 255}, {440, 35, 255, 255, 255}, {550, 80, 255, 0, 0},
    };
    for (const auto& e : is) CHECK(p.is(e.x, e.y, e.r, e.g, e.b));
}

void test_svg_default_fill() {
    Page p("<style>svg{display:block} .cur{fill:currentColor} .none{fill:none}</style><div style=\"color:red\">"
           "<svg width=300 height=20><rect width=100 height=20 /><rect x=100 width=100 height=20 fill=currentColor />"
           "<rect x=200 width=100 height=20 fill=blue /></svg>"
           "<svg width=300 height=20 class=cur><rect width=100 height=20 /><g color=lime><rect x=100 width=100 height=20 /></g>"
           "<rect x=200 width=100 height=20 fill=blue /></svg>"
           "<svg width=300 height=20 class=none><rect width=100 height=20 /><rect x=100 width=100 height=20 stroke=currentColor stroke-width=10 /></svg>"
           "<svg width=300 height=20 style=\"fill:blue\"><rect width=100 height=20 /><rect x=100 width=100 height=20 fill=currentColor /></svg></div>");
    CHECK(p.is(50, 10, 0, 0, 0) && p.is(150, 10, 255, 0, 0) && p.is(250, 10, 0, 0, 255));
    CHECK(p.is(50, 30, 255, 0, 0) && p.is(150, 30, 0, 255, 0) && p.is(250, 30, 0, 0, 255));
    CHECK(p.is(50, 50, 255, 255, 255) && p.is(102, 50, 255, 0, 0));
    CHECK(p.is(50, 70, 0, 0, 255) && p.is(150, 70, 255, 0, 0)); // currentColor is the colour, not the fill
}

// A script changes what the shapes of a page that is already shown are filled with.
void test_svg_fill_change() {
    Page p("<style>svg{display:block} .cur{fill:currentColor} .lime{fill:lime}</style>"
           "<svg id=s width=100 height=20><style>.hot{fill:red}</style><path id=p d=\"M0 0H50V20H0z\"/><rect x=50 width=50 height=20 /></svg>");
    if (!p.b.js_engine().available()) return;
    auto after = [&p](const char* code) {
        p.b.js_engine().eval(code);
        p.b.tick_frame(false);
        p.b.render_software();
    };
    CHECK(p.is(25, 10, 0, 0, 0) && p.is(75, 10, 0, 0, 0));
    after("p.setAttribute('class', 'hot')");
    CHECK(p.is(25, 10, 255, 0, 0) && p.is(75, 10, 0, 0, 0));
    after("p.removeAttribute('class')");
    CHECK(p.is(25, 10, 0, 0, 0));
    after("s.setAttribute('class', 'lime')");
    CHECK(p.is(25, 10, 0, 255, 0) && p.is(75, 10, 0, 255, 0));
    after("s.setAttribute('class', 'cur'); s.style.color = 'blue'");
    CHECK(p.is(25, 10, 0, 0, 255));
    after("s.style.color = 'red'");
    CHECK(p.is(25, 10, 255, 0, 0));
    after("s.removeAttribute('class')");
    CHECK(p.is(25, 10, 0, 0, 0));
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
    if (p.b.js_engine().available()) {
        CHECK(p.is(50, 10, 255, 0, 0));
        CHECK(p.is(150, 10, 0, 0, 255));
        CHECK(p.is(5, 60, 0, 255, 0));
        CHECK(p.out() == "0,0,255,255,255,255");
    }

    // A canvas over the memory budget reports its size, but keeps no pixels and is not re-created.
    Canvas2D big(nullptr, 1000000, 1000000);
    CHECK(big.width() == 1000000 && big.height() == 1000000 && big.image()->rgba.empty());
    big.fill_rect(0, 0, 10, 10);
    big.stroke_rect(0, 0, 10, 10);
    big.clear_rect(0, 0, 10, 10);
    CHECK(!big.image()->valid());
}

// A child that moves the edge of a blurred group leaves the pixels out of its reach alone.
void test_blur_grid() {
    constexpr int W = 400, H = 100;
    FontEngine fonts;
    std::vector<uint8_t> first, now(W * H * 4u);
    int worst = 0;
    for (int k = 0; k < 9; ++k) {
        DisplayList dl;
        dl.content_height = H;
        FilterOp blur;
        blur.kind = FilterOp::Kind::Blur;
        blur.amount = 20;
        dl.cmds.push_back(layer_cmd(1.0f, BlendMode::Normal, {blur}));
        dl.fill_rect({static_cast<float>(10 + k), static_cast<float>(10 + k), 20, 20}, Color::black());
        dl.fill_rect({300, 30, 41, 37}, Color::black());
        DisplayList::pop_layer_into(dl.cmds);
        SoftwareRenderer::render_area(dl, DisplayIndex(dl.cmds), fonts, now.data(), W, {0, 0, W, H}, 0, 0, 1);
        if (k == 0) first = now;
        for (int y = 0; y < H; ++y)
            for (size_t i = (static_cast<size_t>(y) * W + 200u) * 4u; i < static_cast<size_t>(y + 1) * W * 4u; ++i)
                worst = std::max(worst, std::abs(now[i] - first[i]));
    }
    CHECK(first[(50 * W + 320) * 4] < 200);
    CHECK(worst == 0);
}

// Shapes and text at half pixels are in the same place, wherever the painted area starts.
void test_half_pixels() {
    constexpr int W = 200, H = 160;
    FontEngine fonts;
    const auto img = make_image(8, 8, [](int x, int y) { return Color::rgb(static_cast<uint8_t>(x * 30), static_cast<uint8_t>(y * 30), 90); });
    DisplayList dl;
    dl.content_height = H;
    DrawCmd c;
    c.op = DrawOp::BorderRect;
    c.rect = {10.5f, 20.5f, 50, 60};
    c.bt = c.br = c.bb = c.bl = 3;
    c.ct = c.cr = c.cb = c.cl = Color::rgb(0, 0, 200);
    dl.cmds.push_back(c);
    dl.fill_rect({70.5f, 20.5f, 20, 20}, Color::rgb(200, 0, 0), 4.0f);
    dl.fill_rect({23.26f, 91.22f, 71.24f, 30.28f}, Color::rgb(0, 150, 0)); // ends at 94.5, give or take a rounding error
    c = {};
    c.op = DrawOp::Image;
    c.rect = {100.5f, 20.5f, 16, 16};
    c.image = img;
    dl.cmds.push_back(c);
    for (int i = 0; i < 8; ++i) {
        c = {};
        c.op = DrawOp::Text;
        c.text = "half";
        c.font_size = 14;
        c.lines.under = true;
        c.lines.under_color = c.color;
        c.rect = {120.5f, 10.0f + static_cast<float>(i) * 17.125f, 40, 17};
        dl.cmds.push_back(c);
    }
    const DisplayIndex index(dl.cmds);
    std::vector<uint8_t> whole(W * H * 4u), part;
    SoftwareRenderer::render_area(dl, index, fonts, whole.data(), W, {0, 0, W, H}, 0, 0, 1);
    int worst = 0;
    for (int k = 1; k < H; ++k) {
        const int w = W - k, h = H - k;
        part.assign(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u, 0);
        SoftwareRenderer::render_area(dl, index, fonts, part.data(), w, {0, 0, w, h}, static_cast<float>(-k), static_cast<float>(-k), 1);
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w * 4; ++x)
                worst = std::max(worst, std::abs(part[static_cast<size_t>(y * w * 4 + x)] - whole[static_cast<size_t>((y + k) * W + k) * 4u + static_cast<size_t>(x)]));
    }
    CHECK(worst <= 1);
}

// Small deterministic generator, so a failure can be repeated from its seed.
struct Rng {
    uint32_t s;
    uint32_t next() { s ^= s << 13; s ^= s >> 17; s ^= s << 5; return s; }
    int upto(int n) { return static_cast<int>(next() % static_cast<uint32_t>(n)); }
    float real(float a, float b) { return a + (b - a) * static_cast<float>(next() % 10000u) / 10000.0f; }
};

FilterOp op(FilterOp::Kind kind, float amount) {
    FilterOp f;
    f.kind = kind;
    f.amount = amount;
    return f;
}

// Random drawing commands, with balanced groups and clips `depth` levels deep.
void random_commands(Rng& g, std::vector<DrawCmd>& out, int count, int depth, const std::shared_ptr<Image>& img) {
    for (int i = 0; i < count; ++i) {
        DrawCmd c;
        c.rect = {g.real(-20, 280), g.real(-20, 1100), g.real(5, 120), g.real(5, 120)};
        c.color = Color::rgba(static_cast<uint8_t>(g.upto(256)), static_cast<uint8_t>(g.upto(256)), static_cast<uint8_t>(g.upto(256)),
                              g.upto(2) ? uint8_t{255} : uint8_t{140});
        c.radius = g.upto(2) ? 0.0f : g.real(1, 20);
        if (g.upto(4) == 0) c.radii = {g.real(0, 30), 0.0f, g.real(0, 30), 3.0f};
        switch (depth > 0 ? g.upto(10) : g.upto(6)) {
        case 0: c.op = DrawOp::FillRect; break;
        case 1:
            c.op = DrawOp::ShadowRect;
            c.blur = g.real(0, 30);
            c.shadow_inset = g.upto(3) == 0;
            if (c.shadow_inset) { c.shadow_dx = g.real(-9, 9); c.shadow_spread = g.real(0, 6); }
            break;
        case 2:
            c.op = DrawOp::BorderRect;
            c.bt = c.br = c.bb = c.bl = 3.0f;
            c.ct = c.cr = c.cb = c.cl = c.color;
            break;
        case 3:
            c.op = DrawOp::Text;
            c.text = "damage";
            c.font_size = g.real(8, 30);
            c.rect.w = c.font_size * 4.0f;
            c.rect.h = c.font_size * 1.2f;
            break;
        case 4: c.op = DrawOp::Image; c.image = img; break;
        case 5:
            c.op = DrawOp::Backdrop;
            c.blur = g.real(0.5f, 12);
            if (g.upto(2)) {
                auto l = std::make_shared<LayerParams>();
                l->filters = {op(FilterOp::Kind::Contrast, g.real(0, 3)), op(FilterOp::Kind::Blur, c.blur), op(FilterOp::Kind::HueRotate, g.real(0, 360))};
                c.layer = l;
            }
            break;
        case 6:
            DisplayList::push_clip_into(out, {c.rect.x, c.rect.y, 200, 300}, c.radius);
            random_commands(g, out, 3, depth - 1, img);
            DisplayList::pop_clip_into(out);
            continue;
        case 7: {
            const float a = g.upto(3) ? 0.0f : g.real(-1, 1), k = g.real(0.5f, 1.6f);
            const float m[6] = {k * std::cos(a), k * std::sin(a), -k * std::sin(a), k * std::cos(a), g.real(-50, 50), g.real(-200, 200)};
            DisplayList::push_transform_into(out, m);
            random_commands(g, out, 3, depth - 1, img);
            DisplayList::pop_transform_into(out);
            continue;
        }
        default: {
            auto l = std::make_shared<LayerParams>();
            l->opacity = g.real(0.3f, 1);
            if (g.upto(3) == 0) l->blend = BlendMode::Multiply;
            const int kind = g.upto(4);
            if (kind == 0) l->filters.push_back({FilterOp::Kind::Blur, g.real(1, 20), 0, 0, Color()});
            if (kind == 1) l->filters.push_back({FilterOp::Kind::DropShadow, g.real(0, 8), 9, -7, Color::black()});
            out.push_back(DisplayList::push_layer_cmd(l));
            random_commands(g, out, 3, depth - 1, img);
            if (g.upto(3) == 0) { // a mask
                auto m = std::make_shared<LayerParams>();
                m->composite = static_cast<LayerComposite>(1 + g.upto(3));
                m->luminance = g.upto(2) == 0;
                out.push_back(DisplayList::push_layer_cmd(m));
                random_commands(g, out, g.upto(3), 0, img);
                DisplayList::pop_layer_into(out);
            }
            DisplayList::pop_layer_into(out);
            continue;
        }
        }
        out.push_back(std::move(c));
    }
}

// Page tiles whose textures are updated in part show the same as tiles uploaded completely.
void test_gl_partial_upload(Both& t) {
#ifdef BRWSR_HAS_GL
    DisplayList dl;
    dl.content_height = 700;
    dl.generation = 1;
    for (int i = 0; i < 12; ++i)
        dl.fill_rect({i * 40.0f, 0, 40, 700}, Color::rgb(static_cast<uint8_t>(i * 20), 90, static_cast<uint8_t>(255 - i * 20)));
    auto read = [&](TileCache& cache) {
        t.gl.render_tiled(cache, dl, t.fonts, 0, 0, 1, kGlW, kGlH);
        std::vector<uint8_t> px(static_cast<size_t>(kGlW) * kGlH * 4u);
        glReadPixels(0, 0, kGlW, kGlH, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
        return px;
    };
    TileCache kept;
    const auto first = read(kept);
    CHECK(!kept.find_tile(0, 1, kGlW)->gl_dirty);
    dl.fill_rect({33, 21, 7, 9}, Color::black());
    dl.fill_rect({static_cast<float>(kGlW) - 5.0f, 60, 5, 30}, Color::white());
    ++dl.generation;
    const auto part = read(kept);
    CHECK(!kept.find_tile(0, 2, kGlW)->gl_dirty && kept.find_tile(0, 2, kGlW)->gl_damage.empty());
    TileCache fresh;
    CHECK(part == read(fresh) && part != first);
#else
    (void)t;
#endif
}

// Two backdrops at the border between the first two tiles: a wide blur on one side carries changes to the border,
// a narrow one on the other side reads a little of it. Which side is which is random.
void border_commands(Rng& g, std::vector<DrawCmd>& out) {
    const bool mirror = g.upto(2) != 0;
    auto place = [&](float x, float y, float w, float h) { return Rect{x, mirror ? 1024.0f - y - h : y, w, h}; };
    for (int i = 0; i < 3; ++i) {
        const Color c = Color::rgb(static_cast<uint8_t>(g.upto(256)), static_cast<uint8_t>(g.upto(256)), static_cast<uint8_t>(g.upto(256)));
        DisplayList::fill_rect_into(out, place(g.real(-20, 150), g.real(538, 600), g.real(80, 250), g.real(30, 80)), c);
    }
    DrawCmd c;
    c.op = DrawOp::Backdrop;
    c.rect = place(g.real(-20, 60), 512.0f + g.real(0, 6), g.real(200, 300), g.real(70, 120));
    c.blur = g.real(20, 40);
    out.push_back(c);
    c.rect = place(g.real(-20, 60), g.real(420, 490), g.real(200, 300), g.real(100, 140));
    c.blur = g.real(3, 8);
    const bool clipped = g.upto(2) != 0;
    if (clipped) DisplayList::push_clip_into(out, place(-20, 400, 320, g.real(106, 112)), 0.0f);
    out.push_back(c);
    if (clipped) DisplayList::pop_clip_into(out);
}

// True if a backdrop in one of the first two tiles reads another one that lies completely outside of that tile.
bool has_backdrop_chain(const DisplayList& dl) {
    const PaintSnapshot snap(dl, 1.0f);
    for (const Rect& tile : {Rect{0, 0, 320, 512}, Rect{0, 512, 320, 512}}) {
        for (size_t i = 0; i < snap.backdrops.size(); ++i) {
            const auto& b = snap.backdrops[i];
            const Rect seen = rect_intersect(b.rect, tile);
            if (seen.empty()) continue;
            const float m = static_cast<float>(b.margin);
            const Rect read = rect_intersect({seen.x - m, seen.y - m, seen.w + 2 * m, seen.h + 2 * m}, b.source);
            for (size_t j = 0; j < i; ++j) {
                const Rect& below = snap.backdrops[j].rect;
                if (rect_intersect(below, tile).empty() && !rect_intersect(below, read).empty()) return true;
            }
        }
    }
    return false;
}

// Tiles painted only where the page changed look like tiles painted from scratch.
void test_partial_raster() {
    constexpr int W = 320;
    FontEngine fonts;
    const auto img = make_image(8, 8, [](int x, int y) { return Color::rgb(static_cast<uint8_t>(x * 30), static_cast<uint8_t>(y * 30), 90); });
    // Another image in the same place, as a changed CSS mask gives.
    const auto masked = make_image(8, 8, [](int x, int y) { return Color::rgba(200, 40, 90, (x + y) & 1 ? 255 : 0); });
    int worst = 0, partial = 0, full = 0, chains = 0;
    for (uint32_t seed = 1; seed <= 120; ++seed) {
        Rng g{seed * 7919u};
        DisplayList dl;
        dl.content_height = 1100;
        dl.generation = 1;
        if (seed <= 60) {
            random_commands(g, dl.cmds, 14, 3, img);
        } else {
            random_commands(g, dl.cmds, 4, 1, img);
            border_commands(g, dl.cmds);
        }
        TileCache kept;
        kept.prepare(dl, fonts, W, 0, 1100, 1, 0);
        for (int step = 0; step < 6; ++step) {
            ++dl.generation;
            std::vector<DrawCmd> extra;
            switch (g.upto(3)) {
            case 0: // something new, somewhere in the paint order and outside groups
                random_commands(g, extra, 1, 2, img);
                dl.cmds.insert(g.upto(2) ? dl.cmds.begin() : dl.cmds.end(), extra.begin(), extra.end());
                break;
            case 1: { // a command moves
                DrawCmd& c = dl.cmds[static_cast<size_t>(g.upto(static_cast<int>(dl.cmds.size())))];
                c.rect.x += 13.0f;
                break;
            }
            default: { // a command changes its colour or image
                DrawCmd& c = dl.cmds[static_cast<size_t>(g.upto(static_cast<int>(dl.cmds.size())))];
                c.color.r = static_cast<uint8_t>(c.color.r ^ 0x80);
                if (c.op == DrawOp::Image) c.image = c.image == img ? masked : img;
                break;
            }
            }
            const uint64_t before = kept.painted_pixels();
            kept.prepare(dl, fonts, W, 0, 1100, 1, 0);
            const uint64_t painted = kept.painted_pixels() - before;
            TileCache fresh;
            fresh.prepare(dl, fonts, W, 0, 1100, 1, 0);
            if (painted >= fresh.painted_pixels()) ++full;
            else if (painted > 0) ++partial;
            if (has_backdrop_chain(dl)) ++chains;
            for (int t = 0; t < 3; ++t) {
                const SurfaceTile* a = kept.find_tile(t, dl.generation, W);
                const SurfaceTile* b = fresh.find_tile(t, dl.generation, W);
                if (!a || !b || a->rgba.size() != b->rgba.size()) { worst = 255; continue; }
                for (size_t i = 0; i < a->rgba.size(); ++i) {
                    const int d = std::abs(a->rgba[i] - b->rgba[i]);
                    if (d <= std::max(worst, 2)) continue;
                    worst = d;
                    std::fprintf(stderr, "  seed %u step %d: (%d,%d) in tile %d is %d instead of %d\n", seed, step,
                                 static_cast<int>(i / 4 % W), static_cast<int>(i / 4 / W), t, a->rgba[i], b->rgba[i]);
                }
            }
        }
    }
    CHECK(worst <= 2);
    CHECK(partial > 4 * full && chains >= 100); // otherwise the comparison shows little
}

void test_damage_size() {
    FontEngine fonts;
    DisplayList dl;
    dl.content_height = 1000;
    for (int i = 0; i < 40; ++i) dl.fill_rect({10, i * 25.0f, 700, 20}, Color::rgb(200, 220, 240));
    dl.generation = 1;
    TileCache tc;
    tc.prepare(dl, fonts, 800, 0, 1000, 1, 0);
    CHECK(tc.painted_pixels() == 800u * 1000u);
    auto step = [&]() {
        const uint64_t before = tc.painted_pixels();
        ++dl.generation;
        tc.prepare(dl, fonts, 800, 0, 1000, 1, 0);
        return tc.painted_pixels() - before;
    };
    CHECK(step() == 0); // nothing changed
    dl.fill_rect({100, 100, 1, 16}, Color::black());
    CHECK(step() < 300);
    dl.cmds.pop_back();
    CHECK(step() < 300);
    // Two small changes far apart do not repaint what is between them.
    dl.fill_rect({5, 5, 10, 10}, Color::black());
    dl.fill_rect({700, 900, 10, 10}, Color::black());
    CHECK(step() < 1000);
    // An image is exchanged for one of the same size.
    dl.cmds.push_back(image_cmd({300, 500, 16, 16}, make_image(16, 16, [](int, int) { return Color::black(); })));
    CHECK(step() < 600);
    dl.cmds.back().image = make_image(16, 16, [](int, int) { return Color::white(); });
    const uint64_t swapped = step();
    CHECK(swapped >= 256 && swapped < 600);
    // A turning element only touches its surroundings.
    const float m[6] = {0.8f, 0.6f, -0.6f, 0.8f, 200, -60};
    DisplayList::push_transform_into(dl.cmds, m);
    dl.fill_rect({200, 200, 20, 20}, Color::black());
    DisplayList::pop_transform_into(dl.cmds);
    CHECK(step() < 2500);
    CHECK(tc.find_tile(0, dl.generation, 800)->gl_dirty); // never uploaded, so the whole tile still has to be
}

// The blur of an element across the border of two tiles sees the pixels on both sides.
// Tiles that share a pass because of their wide layers look like tiles painted one by one.
void test_shared_layers() {
    constexpr int W = 320;
    FontEngine fonts;
    const auto img = make_image(8, 8, [](int x, int y) { return Color::rgb(static_cast<uint8_t>(x * 30), static_cast<uint8_t>(y * 30), 90); });
    int worst = 0;
    for (uint32_t seed = 1; seed <= 20; ++seed) {
        Rng g{seed * 104729u};
        DisplayList dl;
        dl.content_height = 1500;
        dl.generation = 1;
        random_commands(g, dl.cmds, 4, 1, img);
        for (int i = 0; i < 3; ++i) {
            auto l = std::make_shared<LayerParams>();
            l->filters.push_back({FilterOp::Kind::Blur, g.real(20, 400), 0, 0, Color()});
            dl.cmds.push_back(DisplayList::push_layer_cmd(l));
        }
        dl.fill_rect({0, 0, W, 1500}, Color::rgb(20, 60, 200));
        random_commands(g, dl.cmds, 6, 1, img);
        for (int i = 0; i < 3; ++i) DisplayList::pop_layer_into(dl.cmds);
        random_commands(g, dl.cmds, 4, 1, img);
        TileCache apart, shared, bands;
        apart.set_surface_limit(size_t{1} << 40);
        shared.set_surface_limit(W * (1536 + 2 * 512) * 4); // a backdrop blur can read up to 512 px beyond the tiles
        bands.set_surface_limit(W * 1100 * 4);
        for (TileCache* tc : {&apart, &shared, &bands}) tc->prepare(dl, fonts, W, 0, 1500, 1, 0);
        if (shared.shared_passes() != 1 || bands.shared_passes() < 2)
            std::fprintf(stderr, "  seed %u: %d shared and %d band passes\n", seed, static_cast<int>(shared.shared_passes()), static_cast<int>(bands.shared_passes()));
        CHECK(apart.shared_passes() == 0 && shared.shared_passes() == 1 && bands.shared_passes() > 1);
        for (const TileCache* tc : {&shared, &bands}) {
            for (int t = 0; t < 3; ++t) {
                const SurfaceTile* a = apart.find_tile(t, 1, W);
                const SurfaceTile* b = tc->find_tile(t, 1, W);
                if (!a || !b || a->rgba.size() != b->rgba.size()) { worst = 255; continue; }
                for (size_t i = 0; i < a->rgba.size(); ++i) worst = std::max(worst, std::abs(a->rgba[i] - b->rgba[i]));
            }
        }
    }
    CHECK(worst <= 2);
}

// A change is carried into the next tile by two backdrops, the first of which lies completely outside of that tile.
void test_backdrop_chain() {
    FontEngine fonts;
    auto tile_matches = [&](const Rect& second, bool clipped, bool reaches) {
        DisplayList dl;
        dl.content_height = 1024;
        dl.generation = 1;
        dl.fill_rect({0, 540, 100, 60}, Color::white());
        DrawCmd c;
        c.op = DrawOp::Backdrop;
        c.rect = {0, 513, 100, 87};
        c.blur = 19.5f;
        dl.cmds.push_back(c);
        if (clipped) DisplayList::push_clip_into(dl.cmds, {0, 400, 100, 110}, 0.0f);
        c.rect = second;
        c.blur = 6;
        dl.cmds.push_back(c);
        if (clipped) DisplayList::pop_clip_into(dl.cmds);
        TileCache kept, fresh;
        kept.prepare(dl, fonts, 100, 0, 1024, 1, 0);
        const std::vector<uint8_t> before = kept.find_tile(0, 1, 100)->rgba;
        dl.cmds[0].color = Color::black();
        ++dl.generation;
        kept.prepare(dl, fonts, 100, 0, 1024, 1, 0);
        fresh.prepare(dl, fonts, 100, 0, 1024, 1, 0);
        const SurfaceTile* want = fresh.find_tile(0, 2, 100);
        int changed = 0;
        for (size_t i = 0; i < before.size(); ++i) changed = std::max(changed, std::abs(before[i] - want->rgba[i]));
        CHECK(reaches ? changed > 6 : changed == 0);
        int wrong = 0;
        const std::vector<uint8_t>& got = kept.find_tile(0, 2, 100)->rgba;
        for (size_t i = 0; i < got.size(); ++i) wrong = std::max(wrong, std::abs(got[i] - want->rgba[i]));
        return wrong <= 2;
    };
    CHECK(tile_matches({0, 400, 100, 200}, false, true));  // the second one crosses the border
    CHECK(tile_matches({0, 400, 100, 200}, true, true));   // only its visible part ends before the border
    CHECK(tile_matches({0, 400, 100, 110}, false, false)); // it ends before the border and reads nothing below it
}

void test_backdrop_band_seam() {
    FontEngine fonts;
    DisplayList dl;
    dl.content_height = 1024;
    dl.generation = 1;
    dl.fill_rect({0, 0, 100, 516}, Color::black());
    DrawCmd c;
    c.op = DrawOp::Backdrop;
    c.rect = {0, 460, 100, 100};
    c.blur = 10;
    dl.cmds.push_back(c);
    TileCache tc;
    tc.prepare(dl, fonts, 100, 0, 1024, 1, 0);
    const SurfaceTile* a = tc.find_tile(0, 1, 100);
    const SurfaceTile* b = tc.find_tile(1, 1, 100);
    CHECK(a && b);
    if (!a || !b) return;
    auto row = [](const SurfaceTile* t, int y) { return static_cast<int>(t->rgba[(static_cast<size_t>(y) * 100u + 50u) * 4u]); };
    CHECK(std::abs(row(a, 511) - row(b, 0)) <= 12);
    CHECK(row(a, 511) > 60 && row(b, 3) > 110 && row(b, 3) < 145); // half dark at the edge at 516
}

// Canvas #c of 200x200 px that a script has drawn to; `at` reads its straight RGBA pixels.
struct Canvas {
    Page p;
    explicit Canvas(const std::string& script)
        : p("<canvas id=c width=200 height=200></canvas><script>const c = document.getElementById('c');"
            "const x = c.getContext('2d'); const out = [];" + script +
            ";document.getElementById('out').textContent = out.join();</script>") {}
    const uint8_t* at(int px, int py) const {
        const auto& img = p.b.document()->get_element_by_id("c")->media_image;
        return img->rgba.data() + (static_cast<size_t>(py) * static_cast<size_t>(img->width) + static_cast<size_t>(px)) * 4u;
    }
    bool is(int px, int py, int r, int g, int b, int a = 255, int tol = 3) const {
        const uint8_t* c = at(px, py);
        const bool ok = std::abs(c[3] - a) <= tol && (a == 0 || near_px(c, r, g, b, tol, "canvas", px, py));
        if (std::abs(c[3] - a) > tol) std::fprintf(stderr, "  canvas (%d,%d): alpha %d want %d\n", px, py, c[3], a);
        return ok;
    }
};

void test_canvas_clip() {
    Canvas c(R"JS(
        x.save(); x.beginPath(); x.arc(50, 50, 30, 0, 7); x.clip();
        x.fillStyle = '#f00'; x.fillRect(0, 0, 200, 100);
        x.beginPath(); x.rect(50, 0, 100, 200); x.clip(); // both clips apply
        x.fillStyle = '#00f'; x.fillRect(0, 0, 200, 200);
        x.clearRect(60, 40, 10, 10);
        x.restore();
        x.fillStyle = '#0f0'; x.fillRect(100, 100, 50, 50);
        x.save(); x.clip(new Path2D('M0 150h40v40h-40z M10 160h20v20h-20z'), 'evenodd');
        x.fillStyle = '#000'; x.fillRect(0, 100, 200, 100); x.restore();)JS");
    CHECK(c.is(30, 50, 255, 0, 0) && c.is(70, 60, 0, 0, 255) && c.is(65, 45, 0, 0, 0, 0));
    CHECK(c.is(25, 25, 0, 0, 0, 0) && c.is(90, 50, 0, 0, 0, 0));
    CHECK(c.is(120, 120, 0, 255, 0));
    CHECK(c.is(5, 155, 0, 0, 0) && c.is(20, 170, 0, 0, 0, 0) && c.is(60, 170, 0, 0, 0, 0));
}

void test_canvas_stroke() {
    Canvas c(R"JS(
        x.lineWidth = 20;
        const v = (y, j, k) => { x.lineJoin = j; x.lineCap = k; x.beginPath(); x.moveTo(20, y); x.lineTo(100, y); x.lineTo(100, y + 40); x.stroke(); };
        v(20, 'miter', 'butt');
        x.save(); x.translate(100, 0); x.strokeStyle = '#00f'; x.lineJoin = 'round'; x.lineCap = 'square';
        x.beginPath(); x.moveTo(20, 20); x.lineTo(80, 20); x.stroke(); x.restore();
        x.strokeStyle = '#f00'; x.lineWidth = 10; x.lineCap = 'butt'; x.setLineDash([10, 20]); x.lineDashOffset = -5;
        x.beginPath(); x.moveTo(0, 100); x.lineTo(200, 100); x.stroke();
        out.push(x.getLineDash().join('/')); x.setLineDash([1, -1]); out.push(x.getLineDash().length);
        x.setLineDash([]); x.strokeStyle = '#000'; x.lineWidth = 1;
        x.beginPath(); x.moveTo(0, 130.5); x.lineTo(200, 130.5); x.stroke(); // one full row
        x.beginPath(); x.moveTo(0, 140); x.lineTo(200, 140); x.stroke();     // half of two rows
        x.save(); x.scale(4, 1); x.lineWidth = 5; x.strokeRect(10, 160, 30, 20); x.restore(); // pen is scaled too
        x.beginPath(); x.moveTo(-1e9, 195); x.lineTo(1e9, 195); x.setLineDash([4, 4]); x.lineDashOffset = 0; x.lineWidth = 4; x.stroke();)JS");
    CHECK(c.is(109, 11, 0, 0, 0) && c.is(112, 11, 0, 0, 255) && c.is(19, 20, 0, 0, 0, 0));
    CHECK(c.is(189, 11, 0, 0, 255) && c.is(191, 20, 0, 0, 0, 0));
    CHECK(c.is(2, 100, 0, 0, 0, 0) && c.is(10, 100, 255, 0, 0) && c.is(20, 100, 0, 0, 0, 0) && c.is(40, 100, 255, 0, 0));
    CHECK(c.is(100, 130, 0, 0, 0) && c.is(100, 129, 0, 0, 0, 0) && c.is(100, 131, 0, 0, 0, 0));
    CHECK(c.is(100, 139, 0, 0, 0, 128) && c.is(100, 140, 0, 0, 0, 128));
    CHECK(c.is(31, 170, 0, 0, 0) && c.is(49, 170, 0, 0, 0) && c.is(51, 170, 0, 0, 0, 0) && c.is(100, 158, 0, 0, 0) && c.is(100, 157, 0, 0, 0, 128) && c.is(100, 156, 0, 0, 0, 0));
    int dark = 0;
    for (int i = 0; i < 200; ++i) dark += c.at(i, 195)[3];
    CHECK(std::abs(dark / 255 - 100) <= 4); // half of the line is dashes, wherever they start
    CHECK(c.p.out() == "10/20,2");
}

void test_canvas_composite() {
    // Blue at x 0..20 under orange at x 10..30: only blue, both, only orange, neither.
    struct Case { const char* op; int px[4][4]; };
    static const Case kCases[] = {
        {"source-in",        {{0, 0, 0, 0}, {255, 128, 0, 255}, {0, 0, 0, 0}, {0, 0, 0, 0}}},
        {"source-out",       {{0, 0, 0, 0}, {0, 0, 0, 0}, {255, 128, 0, 255}, {0, 0, 0, 0}}},
        {"source-atop",      {{0, 0, 255, 255}, {255, 128, 0, 255}, {0, 0, 0, 0}, {0, 0, 0, 0}}},
        {"destination-over", {{0, 0, 255, 255}, {0, 0, 255, 255}, {255, 128, 0, 255}, {0, 0, 0, 0}}},
        {"destination-in",   {{0, 0, 0, 0}, {0, 0, 255, 255}, {0, 0, 0, 0}, {0, 0, 0, 0}}},
        {"destination-out",  {{0, 0, 255, 255}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}}},
        {"destination-atop", {{0, 0, 0, 0}, {0, 0, 255, 255}, {255, 128, 0, 255}, {0, 0, 0, 0}}},
        {"lighter",          {{0, 0, 255, 255}, {255, 128, 255, 255}, {255, 128, 0, 255}, {0, 0, 0, 0}}},
        {"copy",             {{0, 0, 0, 0}, {255, 128, 0, 255}, {255, 128, 0, 255}, {0, 0, 0, 0}}},
        {"xor",              {{0, 0, 255, 255}, {0, 0, 0, 0}, {255, 128, 0, 255}, {0, 0, 0, 0}}},
        {"multiply",         {{0, 0, 255, 255}, {0, 0, 0, 255}, {255, 128, 0, 255}, {0, 0, 0, 0}}},
        {"screen",           {{0, 0, 255, 255}, {255, 128, 255, 255}, {255, 128, 0, 255}, {0, 0, 0, 0}}},
        {"difference",       {{0, 0, 255, 255}, {255, 128, 255, 255}, {255, 128, 0, 255}, {0, 0, 0, 0}}},
    };
    for (const Case& k : kCases) {
        Canvas c(std::string("x.fillStyle = '#00f'; x.fillRect(0, 0, 20, 20); x.fillRect(0, 100, 20, 20);"
                             "x.beginPath(); x.rect(0, 0, 200, 50); x.clip();"
                             "x.globalCompositeOperation = '") + k.op + "'; x.fillStyle = '#ff8000'; x.fillRect(10, 0, 20, 20);");
        bool ok = c.is(5, 105, 0, 0, 255); // outside the clip nothing changes
        for (int i = 0; i < 4; ++i) ok = c.is(5 + i * 10, 10, k.px[i][0], k.px[i][1], k.px[i][2], k.px[i][3]) && ok;
        if (!ok) std::fprintf(stderr, "  operation %s\n", k.op);
        CHECK(ok);
    }
    Canvas c("x.globalCompositeOperation = 'xor'; x.globalCompositeOperation = 'nonsense'; out.push(x.globalCompositeOperation)");
    CHECK(c.p.out() == "xor");
}

void test_canvas_shadow() {
    Canvas c(R"JS(
        x.shadowColor = 'rgba(255,0,0,.5)'; x.shadowOffsetX = 50; x.shadowOffsetY = 10;
        x.fillStyle = '#00f'; x.fillRect(10, 10, 30, 30);
        x.shadowColor = '#000'; x.shadowBlur = 20; x.shadowOffsetX = 1050; x.shadowOffsetY = 0;
        x.fillRect(-1000, 100, 60, 60); // only the shadow is in view
        x.shadowBlur = 1e9; x.shadowOffsetX = 0; x.fillStyle = '#0f0'; x.fillRect(150, 150, 20, 20);
        x.shadowColor = 'transparent'; x.shadowBlur = 5; x.fillRect(150, 10, 20, 20);)JS");
    CHECK(c.is(20, 20, 0, 0, 255) && c.is(75, 30, 255, 0, 0, 128) && c.is(75, 15, 0, 0, 0, 0));
    CHECK(c.at(80, 130)[3] > 240 && c.is(50, 130, 0, 0, 0, 128, 8) && c.at(45, 130)[3] > c.at(40, 130)[3]);
    CHECK(c.is(160, 160, 0, 255, 0) && c.is(190, 190, 0, 0, 0, 0) && c.is(148, 20, 0, 0, 0, 0));
}

void test_canvas_paint() {
    Canvas c(R"JS(
        const g = x.createLinearGradient(0, 0, 50, 0);
        x.fillStyle = g; g.addColorStop(0, '#f00'); g.addColorStop(1, '#00f'); // stops added later count
        x.save(); x.translate(100, 0); x.scale(2, 1); x.fillRect(0, 0, 50, 20); x.restore(); // moves with the transform
        const r = x.createRadialGradient(50, 50, 10, 50, 50, 20); r.addColorStop(0, '#0f0'); r.addColorStop(1, '#000');
        x.fillStyle = r; x.fillRect(30, 30, 40, 40);
        const t = document.createElement('canvas'); t.width = t.height = 10;
        const y = t.getContext('2d'); y.fillStyle = '#f0f'; y.fillRect(0, 0, 5, 10);
        const p = x.createPattern(t, 'repeat-x'); y.clearRect(0, 0, 10, 10); // keeps the pixels it was made from
        x.save(); x.translate(0, 100); x.fillStyle = p; x.fillRect(0, 0, 200, 20); x.restore();
        const s = document.createElement('canvas'); s.width = 2; s.height = 1;
        const z = s.getContext('2d'); z.fillStyle = '#f00'; z.fillRect(0, 0, 1, 1); z.fillStyle = '#00f'; z.fillRect(1, 0, 1, 1);
        x.drawImage(s, 0, 150, 40, 20); x.imageSmoothingEnabled = false; x.drawImage(s, 50, 150, 40, 20);
        try { x.createRadialGradient(0, 0, -1, 0, 0, 5); } catch (e) { out.push(e.name); }
        try { x.createLinearGradient(NaN, 0, 1, 1); } catch (e) { out.push(e.name); }
        try { g.addColorStop(2, 'red'); } catch (e) { out.push(e.name); }
        try { g.addColorStop(0, 'bogus'); } catch (e) { out.push(e.name); }
        x.fillStyle = 'red'; x.save(); x.fillStyle = 'rgba(1,2,3,.5)'; out.push(x.fillStyle.replace(/, /g, '/'));
        x.fillStyle = 'bogus'; x.restore(); out.push(x.fillStyle);)JS");
    CHECK(c.is(102, 10, 250, 0, 5, 255, 5) && c.is(150, 10, 127, 0, 128, 255, 5) && c.is(198, 10, 4, 0, 251, 255, 5));
    CHECK(c.is(50, 50, 0, 255, 0) && c.is(65, 50, 0, 121, 0, 255, 8) && c.is(31, 31, 0, 0, 0));
    CHECK(c.is(2, 105, 255, 0, 255) && c.is(7, 105, 0, 0, 0, 0) && c.is(192, 105, 255, 0, 255) && c.is(2, 115, 0, 0, 0, 0));
    CHECK(c.is(20, 160, 124, 0, 131, 255, 6) && c.is(69, 160, 255, 0, 0) && c.is(71, 160, 0, 0, 255));
    CHECK(c.p.out() == "IndexSizeError,TypeError,IndexSizeError,SyntaxError,rgba(1/2/3/0.5),#ff0000");
}

void test_canvas_text() {
    Canvas c(R"JS(
        x.font = 'bold 60px sans-serif'; x.fillStyle = '#000';
        x.fillText('I', 10, 60);
        x.save(); x.translate(100, 60); x.rotate(Math.PI / 2); x.fillText('I', 0, 0); x.restore();
        x.lineWidth = 2; x.strokeStyle = '#f00'; x.strokeText('I', 10, 140);
        const m = x.measureText('I'), n = x.measureText('II');
        out.push(Math.abs(n.width - 2 * m.width) < 1, m.actualBoundingBoxAscent > 35 && m.actualBoundingBoxAscent < 50,
                 m.actualBoundingBoxDescent <= 1, m.fontBoundingBoxAscent > 45);
        x.font = 'nonsense'; out.push(x.font);
        x.font = '300px serif'; out.push(x.measureText('M').width > 200);)JS");
    // Ink of an upright I: taller than wide; turned by 90 degrees it is wider than tall.
    auto ink = [&](int x0, int y0, int x1, int y1) {
        std::array<int, 4> b{x1, y1, x0, y0};
        for (int y = y0; y < y1; ++y)
            for (int x = x0; x < x1; ++x)
                if (c.at(x, y)[3] > 127) b = {std::min(b[0], x), std::min(b[1], y), std::max(b[2], x + 1), std::max(b[3], y + 1)};
        return std::pair<int, int>{b[2] - b[0], b[3] - b[1]};
    };
    const auto up = ink(0, 0, 60, 80), turned = ink(80, 40, 200, 100), outline = ink(0, 80, 60, 160);
    CHECK(up.second > 35 && up.first < up.second / 2);
    CHECK(std::abs(turned.first - up.second) <= 1 && std::abs(turned.second - up.first) <= 1);
    CHECK(std::abs(outline.first - up.first - 2) <= 1 && std::abs(outline.second - up.second - 2) <= 1);
    int filled = 0;
    for (int x = 0; x < 60; ++x) filled += c.at(x, 118)[3] > 127;
    CHECK(filled >= 2 && filled <= 6); // two lines of the outline and nothing between them
    CHECK(c.p.out() == "true,true,true,true,bold 60px sans-serif,true");
}

void test_canvas_text_properties() {
    Canvas c(R"JS(
        const fresh = () => { const g = document.createElement('canvas').getContext('2d'); g.font = '20px sans-serif'; return g; };
        const set = (key, ...values) => { const g = fresh(); return values.map((v) => { g[key] = v; return g[key]; }).join(' '); };
        out.push(set('letterSpacing', '5px', '2', '10%', 'calc(1px + 2px)', '1E1px', '.50EM', 'normal', '-3pt'));
        out.push(set('wordSpacing', '1em'), set('direction', 'rtl', 'RTL', 'inherit'), set('fontKerning', 'none', 'x', 'normal'));
        out.push(set('fontStretch', 'condensed', '75%', 'normal'), set('textRendering', 'geometricPrecision', 'x'));
        out.push(set('filter', 'blur(2px)', 'nope', '', 'inherit', 'blur(2px) x', 'NONE', 'sepia(1)  blur(1em)'));
        const near = (a, b) => Math.abs(a - b) < .02, text = 'AVA to x', g = fresh(), w = g.measureText(text).width;
        const wide = (f) => { g.save(); f(); const m = g.measureText(text); g.restore(); return m; };
        out.push(near(wide(() => { g.letterSpacing = '5px'; }).width, w + 40), near(wide(() => { g.wordSpacing = '10px'; }).width, w + 20));
        out.push(near(wide(() => { g.letterSpacing = '1em'; g.font = '40px sans-serif'; }).width, 2 * w + 8 * 40)); // em follows the font
        out.push(near(g.measureText(text).width, w), wide(() => { g.fontKerning = 'none'; }).width >= w);
        const left = (f) => wide(f).actualBoundingBoxLeft;
        out.push(Math.abs(left(() => { g.direction = 'rtl'; }) - w) < 3, Math.abs(left(() => { g.direction = 'rtl'; g.textAlign = 'end'; })) < 3);
        out.push(Math.abs(left(() => { g.direction = 'rtl'; g.textAlign = 'left'; })) < 3);
        x.font = '20px sans-serif';
        const inherited = () => x.measureText('abc').actualBoundingBoxLeft > 20;
        out.push(inherited()); c.style.direction = 'rtl'; out.push(inherited());
        x.direction = 'ltr'; out.push(inherited()); x.direction = 'inherit'; out.push(inherited()); c.dir = 'ltr'; c.style.direction = ''; out.push(inherited());
        x.filter = 'blur(1px)'; x.letterSpacing = '1px'; c.width = 200; out.push(x.filter, x.letterSpacing, x.direction);)JS");
    CHECK(c.p.out() == "5px 5px 5px 5px 10px 0.5em 0.5em -3pt,1em,rtl rtl inherit,none none normal,condensed condensed normal,geometricPrecision geometricPrecision,"
                       "blur(2px) blur(2px) blur(2px) blur(2px) blur(2px) NONE sepia(1)  blur(1em),true,true,true,true,true,true,true,true,"
                       "false,true,false,true,false,none,0px,inherit");
}

// Chromium's values
void test_canvas_filter() {
    Canvas c(R"JS(
        const cell = (i, f) => { x.save(); x.beginPath(); x.rect(i % 3 * 66, (i / 3 | 0) * 66, 65, 65); x.clip(); x.translate(i % 3 * 66, (i / 3 | 0) * 66); x.fillStyle = '#c03010'; f(); x.restore(); };
        const box = () => x.fillRect(10, 10, 40, 30);
        cell(0, () => { x.filter = 'blur(4px)'; box(); });
        cell(1, () => { x.filter = 'drop-shadow(6px 6px 2px #000)'; box(); });
        cell(2, () => { x.filter = 'blur(2px)'; x.shadowColor = '#008000'; x.shadowOffsetX = x.shadowOffsetY = 10; box(); });
        cell(3, () => { x.filter = 'opacity(50%)'; x.globalAlpha = .5; box(); });
        cell(4, () => { x.fillStyle = '#1060c8'; x.fillRect(0, 0, 65, 65); x.fillStyle = '#c03010'; x.globalCompositeOperation = 'copy'; x.scale(.5, .5); x.filter = 'blur(4px)'; x.fillRect(20, 20, 80, 60); });
        cell(5, () => { x.filter = 'brightness(50%)'; x.fillStyle = '#fff'; box(); x.clearRect(20, 20, 10, 10); });
        cell(6, () => { x.filter = 'blur(4px)'; x.fillRect(-40, 10, 60, 30); });
        cell(7, () => { x.filter = 'invert(1)'; x.shadowColor = '#000'; x.shadowOffsetX = 1000; x.fillRect(-990, 10, 40, 30); });
        cell(8, () => { x.filter = 'blur(1px)'; x.fillRect(1e6, 0, 10, 10); x.fillRect(0, 0, 0, 0); });
        cell(8, () => { x.filter = 'opacity(0) drop-shadow(1e9px 0 1e9px red)'; x.shadowColor = '#000'; x.shadowOffsetX = 1e7; x.fillRect(-2e7, 0, 4e7, 60); });)JS");
    CHECK(c.is(35, 25, 192, 48, 16) && c.is(12, 25, 192, 48, 16, 183, 4) && c.is(8, 25, 192, 48, 16, 93, 4) && c.is(60, 60, 0, 0, 0, 0));
    CHECK(c.is(66 + 52, 42, 0, 0, 0, 230, 30) && c.at(66 + 56, 46)[3] > 30 && c.is(66 + 30, 25, 192, 48, 16));
    CHECK(c.is(132 + 12, 25, 192, 48, 16, 223, 5) && c.is(132 + 56, 46, 0, 128, 0, 230, 8)); // the shadow is that of the blurred box
    CHECK(c.is(30, 66 + 25, 192, 48, 16, 64));
    CHECK(c.is(66 + 12, 66 + 25, 192, 48, 16, 183, 4) && c.is(66 + 60, 66 + 60, 0, 0, 0, 0));
    CHECK(c.is(132 + 15, 66 + 15, 127, 127, 127) && c.is(132 + 25, 66 + 25, 0, 0, 0, 0));
    CHECK(c.is(1, 132 + 25, 192, 48, 16) && c.is(22, 132 + 25, 192, 48, 16, 72, 5));
    CHECK(c.is(66 + 30, 132 + 25, 0, 0, 0, 255) && c.is(66 + 60, 132 + 25, 0, 0, 0, 0));
    CHECK(c.is(132 + 30, 132 + 25, 0, 0, 0, 0)); // far away and without much memory
}

void test_canvas_paths() {
    Canvas c(R"JS(
        const p = new Path2D('M10 10h40v40h-40z');
        x.beginPath(); x.rect(100, 100, 20, 20);
        x.fillStyle = '#f00'; x.fill(p);
        x.fillStyle = '#00f'; x.fill(); // the path of the context is still the rectangle
        const q = new Path2D(); q.addPath(p, { a: .5, b: 0, c: 0, d: .5, e: 100, f: 0 });
        x.fillStyle = '#0f0'; x.fill(q);
        out.push(x.isPointInPath(p, 20, 20), x.isPointInPath(p, 60, 20), x.isPointInPath(110, 110), x.isPointInPath(90, 110));
        x.lineWidth = 6; out.push(x.isPointInStroke(p, 52, 30), x.isPointInStroke(p, 30, 30));
        x.fillStyle = '#000'; x.beginPath(); x.roundRect(10, 100, 60, 40, [20, 0]); x.fill();
        x.beginPath(); x.moveTo(10, 180); x.arcTo(60, 180, 60, 130, 20); x.lineTo(60, 160); x.lineWidth = 2; x.stroke();
        try { x.arc(0, 0, -1, 0, 1); } catch (e) { out.push(e.name); }
        x.beginPath(); x.moveTo(150, 150); x.lineTo(170, 150); x.lineTo(170, 170); x.closePath(); x.lineTo(150, 190); x.stroke();)JS");
    CHECK(c.is(30, 30, 255, 0, 0) && c.is(110, 110, 0, 0, 255) && c.is(110, 10, 0, 255, 0) && c.is(130, 10, 0, 0, 0, 0));
    CHECK(c.is(12, 102, 0, 0, 0, 0) && c.is(68, 102, 0, 0, 0) && c.is(12, 138, 0, 0, 0) && c.is(68, 138, 0, 0, 0, 0));
    CHECK(c.is(30, 180, 0, 0, 0) && c.is(59, 179, 0, 0, 0, 0) && c.is(53, 173, 0, 0, 0, 200, 56));
    CHECK(c.is(150, 180, 0, 0, 0)); // the line after closePath() starts at the start of the subpath
    CHECK(c.p.out() == "true,false,true,false,true,false,IndexSizeError");

    Canvas r("x.fillRect(0, 0, 50, 50); x.lineWidth = 9; c.width = c.width; out.push(x.lineWidth); x.fillRect(100, 100, 9, 9);");
    CHECK(r.is(20, 20, 0, 0, 0, 0) && r.is(104, 104, 0, 0, 0) && r.p.out() == "1");
}

// A Path2D that fails half way, inside transformed groups, leaves the context as it was.
void test_canvas_path_failure() {
    Canvas c(R"JS(
        x.beginPath(); x.rect(100, 20, 10, 10); // stays the current path through all of it
        let p = new Path2D('M0 0h5v5z');
        for (let i = 0; i < 200000; i++) { const q = new Path2D(); q.addPath(p, { a: 1, b: 0, c: 0, d: 1, e: 1, f: 0 }); p = q; }
        const outer = new Path2D(); outer.addPath(p, { a: 1, b: 0, c: 0, d: 1, e: 30, f: 30 });
        for (const f of [() => x.fill(outer), () => x.clip(outer), () => x.stroke(outer),
                         () => x.isPointInPath(outer, 1, 1), () => x.isPointInStroke(outer, 1, 1)]) {
            try { f(); out.push('done'); } catch (e) { out.push(e.name); }
        }
        x.fillStyle = '#00f'; x.fill();
        x.fillStyle = '#f00'; x.beginPath(); x.rect(20, 20, 10, 10); x.fill();)JS");
    CHECK(c.p.out() == "RangeError,RangeError,RangeError,RangeError,RangeError");
    CHECK(c.is(105, 25, 0, 0, 255) && c.is(25, 25, 255, 0, 0) && c.is(55, 55, 0, 0, 0, 0));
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

void test_per_corner_border_radius_css() {
    auto doc = parse_html(R"HTML(<!DOCTYPE html><html><head></head><body>
        <div id="a"></div><div id="b"></div><div id="c"></div><div id="d"></div>
        <div id="e"></div><div id="f"></div><div id="g"></div><div id="h"></div>
        <div id="i"></div><div id="p"><div id="k"></div></div>
    </body></html>)HTML");
    auto sheet = parse_css(R"CSS(
        #a { border-radius: 10px; }
        #b { border-radius: 10px 4px; }
        #c { border-radius: 10px 6px 2px; }
        #d { border-radius: 10px 10px 0 0; }
        #e { border-radius: 12px 0 6px 0 / 12px 0 6px 0; }
        #f { border-top-left-radius: 10px; }
        #g { border-radius: 10px; border-bottom-left-radius: 0; border-bottom-right-radius: 0; }
        #h { border-top-right-radius: 8px 4px; }
        #i { border-radius: 10px; border-top-right-radius: initial; }
        #p { border-radius: 12px 4px 0 8px; }
        #k { border-radius: inherit; }
    )CSS", 800.0f, 600.0f);
    auto styles = compute_styles(*doc, {sheet}, 800.0f, 600.0f);
    auto check_r = [&](const char* id, float tl, float tr, float br, float bl) {
        const Node* n = doc->get_element_by_id(id);
        CHECK(n != nullptr);
        if (!n) return;
        const CornerStyle corners = styles[n].corners.get();
        CHECK((corners.x == corners.y) == (std::string_view(id) != "h"));
        CHECK(std::fabs(corners.x[0].value - tl) < 1e-3f);
        CHECK(std::fabs(corners.x[1].value - tr) < 1e-3f);
        CHECK(std::fabs(corners.x[2].value - br) < 1e-3f);
        CHECK(std::fabs(corners.x[3].value - bl) < 1e-3f);
    };
    check_r("a", 10, 10, 10, 10);
    check_r("b", 10, 4, 10, 4);
    check_r("c", 10, 6, 2, 6);
    check_r("d", 10, 10, 0, 0);
    check_r("e", 12, 0, 6, 0);
    check_r("f", 10, 0, 0, 0);
    check_r("g", 10, 10, 0, 0);
    check_r("h", 0, 8, 0, 0);
    check_r("i", 10, 0, 10, 10);
    check_r("k", 12, 4, 0, 8);
}

void test_per_corner_border_radius_pixels() {
    // Top-left & top-right rounded, bottom-left & bottom-right crisp square.
    Page p(R"HTML(
        <div style="width:100px;height:40px;background:#006666;border-radius:12px 12px 0 0"></div>
        <div style="margin-top:10px;width:100px;height:40px;background:#006666;border-top-left-radius:12px"></div>
        <div style="margin-top:10px;width:100px;height:40px;overflow:hidden;border-radius:12px 12px 0 0">
            <div style="width:100px;height:40px;background:#cc0000"></div>
        </div>
    )HTML", 200, 200);
    // Box 1: y in [0, 40), border-radius: 12px 12px 0 0
    CHECK(p.is(0, 0, 255, 255, 255));
    CHECK(p.is(99, 0, 255, 255, 255));
    CHECK(p.is(0, 39, 0, 102, 102));
    CHECK(p.is(99, 39, 0, 102, 102));
    CHECK(p.is(50, 20, 0, 102, 102));
    // Box 2: y in [50, 90), border-top-left-radius: 12px (Slashdot .nav-wrap case)
    CHECK(p.is(0, 50, 255, 255, 255));
    CHECK(p.is(99, 50, 0, 102, 102));
    CHECK(p.is(0, 89, 0, 102, 102));
    CHECK(p.is(99, 89, 0, 102, 102));
    // Box 3: y in [100, 140), overflow:hidden with per-corner rounded clip
    CHECK(p.is(0, 100, 255, 255, 255));
    CHECK(p.is(99, 100, 255, 255, 255));
    CHECK(p.is(0, 139, 204, 0, 0));
    CHECK(p.is(99, 139, 204, 0, 0));
}

// CSS Backgrounds 4: corners with two different radii; (10,5) is inside of a circle but outside of the ellipse
void test_elliptical_radius_pixels() {
    Page p(R"HTML(<style>div{width:100px;height:40px;margin-bottom:10px;box-sizing:border-box}</style>
        <div style="background:#006666;border-radius:50%"></div>
        <div style="background:#006666;border:8px solid #cc0000;border-radius:50%"></div>
        <div style="overflow:hidden;border-radius:50%"><p style="margin:0;height:40px;background:#cc0000"></p></div>
        <div style="background:#006666;border-radius:40px 0 0 0/10px"></div>
    )HTML", 200, 220);
    for (const int y : {0, 50, 100}) {
        CHECK(p.is(10, y + 5, 255, 255, 255));
        CHECK(p.is(89, y + 34, 255, 255, 255));
    }
    CHECK(p.is(50, 1, 0, 102, 102) && p.is(2, 20, 0, 102, 102));
    CHECK(p.is(4, 70, 204, 0, 0) && p.is(50, 54, 204, 0, 0));
    CHECK(p.is(50, 60, 0, 102, 102) && p.is(12, 70, 0, 102, 102));
    CHECK(p.is(50, 101, 204, 0, 0) && p.is(2, 120, 204, 0, 0));
    CHECK(p.is(2, 153, 255, 255, 255) && p.is(2, 161, 0, 102, 102) && p.is(41, 150, 0, 102, 102));
}

// CSS Backgrounds 5: nine parts of 10x10, the upper edge half green and half black
void test_border_image_pixels() {
    const std::string img = "url(\"data:image/svg+xml,%3Csvg xmlns=%27http://www.w3.org/2000/svg%27 width=%2730%27 height=%2730%27 shape-rendering=%27crispEdges%27%3E"
        "%3Crect width=%2730%27 height=%2730%27 fill=%27%23cc0000%27/%3E%3Crect x=%2710%27 width=%275%27 height=%2710%27 fill=%27%23009900%27/%3E"
        "%3Crect x=%2715%27 width=%275%27 height=%2710%27 fill=%27%23000000%27/%3E%3Crect x=%2710%27 y=%2710%27 width=%2710%27 height=%2710%27 fill=%27%230000cc%27/%3E%3C/svg%3E\")";
    Page p("<style>div{width:74px;height:20px;margin-bottom:10px;border:10px solid #ff00ff}</style><div style='border-image:" + img +
               " 10'></div><div style='border-image:" + img + " 10 fill repeat'></div><div style='border-image:" + img +
               " 10 round'></div><div style='margin:20px 10px;border-image:" + img + " 10/10px/10px'></div>", 200, 260);
    CHECK(p.is(5, 5, 204, 0, 0) && p.is(5, 20, 204, 0, 0) && p.is(88, 35, 204, 0, 0));
    CHECK(p.is(20, 5, 0, 153, 0) && p.is(70, 5, 0, 0, 0)); // stretched
    CHECK(p.is(47, 20, 255, 255, 255));
    CHECK(p.is(10, 55, 0, 0, 0) && p.is(14, 55, 0, 153, 0) && p.is(19, 55, 0, 0, 0)); // whole tiles from the middle
    CHECK(p.is(47, 70, 0, 0, 204));
    CHECK(p.is(12, 105, 0, 153, 0) && p.is(76, 105, 0, 153, 0) && p.is(82, 105, 0, 0, 0)); // seven tiles
    CHECK(p.is(5, 165, 204, 0, 0) && p.is(15, 185, 255, 255, 255)); // moved out of the box
}

// Shapes at fractional positions and scales look the same in both renderers.
void test_gl_same_shapes(Both& t) {
    auto shapes = [](DisplayList& dl) {
        const CornerRadii mixed{12, 3, 0, 20};
        DrawCmd s;
        s.op = DrawOp::ShadowRect;
        s.color = Color::rgba(0, 0, 0, 200);
        float x = 20.3f;
        for (float blur : {0.0f, 1.0f, 6.0f, 24.0f}) {
            s.rect = {x, 20.6f, 40, 30};
            s.blur = blur;
            s.radii = blur > 1.0f ? mixed : CornerRadii{};
            dl.cmds.push_back(s);
            x += 80;
        }
        DrawCmd ring = s; // not below the box itself
        float ring_x = 20.3f;
        for (float blur : {0.0f, 12.0f}) {
            ring.rect = {ring_x, 200.6f, 50, 40};
            ring.blur = blur;
            ring.shadow_cut = {ring_x + 5, 206.6f, 42, 31};
            ring.shadow_cut_radii = blur > 0.0f ? CornerRadii{12, 3, 0, 9} : CornerRadii{};
            dl.cmds.push_back(ring);
            ring_x += 90;
        }
        s.shadow_inset = true;
        s.shadow_spread = 3;
        s.shadow_dx = 4;
        s.rect = {x, 20.6f, 50, 40};
        dl.cmds.push_back(s);
        DrawCmd b;
        b.op = DrawOp::BorderRect;
        b.rect = {20.4f, 90.4f, 70.3f, 40.3f};
        b.bt = 1.4f; b.br = 3; b.bb = 5.5f; b.bl = 2;
        b.ct = Color::rgb(200, 0, 0); b.cr = Color::rgb(0, 150, 0); b.cb = Color::rgb(0, 0, 200); b.cl = Color::rgb(120, 120, 0);
        dl.cmds.push_back(b); // mitered
        b.rect.x = 110.4f;
        b.radii = mixed;
        dl.cmds.push_back(b);
        b.rect.x = 200.4f;
        b.radii = {};
        b.ct = b.cr = b.cb = b.cl = Color::rgba(0, 0, 0, 128);
        dl.cmds.push_back(b); // corners are drawn once
        DisplayList::fill_rect_into(dl.cmds, {290.5f, 90.5f, 60.2f, 40.7f}, Color::rgb(0, 100, 200), mixed);
        dl.fill_rect({20.2f, 150.7f, 100, 0.4f}, Color::black()); // hairline
        dl.fill_rect({20.5f, 156.5f, 30.6f, 9.6f}, Color::rgb(0, 100, 0));
    };
    DisplayList dl;
    shapes(dl);
    t.draw(dl);
    CHECK(t.same(0, 0, kGlW, kGlH, 4));
    CHECK(t.is(60, 151, 0, 0, 0) || t.is(60, 150, 0, 0, 0)); // at least one full row
    for (float scale : {1.25f, 0.8f}) {
        DisplayList z;
        const float m[6] = {scale, 0, 0, scale, 3.3f, 7.7f};
        DisplayList::push_transform_into(z.cmds, m);
        shapes(z);
        DrawCmd c;
        c.op = DrawOp::Text;
        c.text = "Scaled text";
        c.font_size = 15;
        c.rect = {20, 180, 120, 18};
        z.cmds.push_back(c);
        c.lines.under = c.lines.through = true;
        c.lines.under_color = c.lines.through_color = c.color;
        c.rect.x = 160.4f;
        z.cmds.push_back(c);
        DisplayList::pop_transform_into(z.cmds);
        t.draw(z);
        CHECK(t.same(0, 0, kGlW, kGlH, 4));
    }
}

// The backdrop blur of an element uses only the pixels below the element, like the software renderer.
void test_gl_backdrop(Both& t) {
    for (float blur : {4.0f, 20.0f, 60.0f}) {
        DisplayList dl;
        dl.fill_rect({0, 0, 100, 200}, Color::black());
        dl.fill_rect({180, 0, 60, 200}, Color::rgb(200, 0, 0));
        DrawCmd c;
        c.op = DrawOp::Backdrop;
        c.rect = {40, 40, 130, 100};
        c.blur = blur;
        dl.cmds.push_back(c);
        t.draw(dl);
        CHECK(t.same(0, 0, 260, 210, 2));
        CHECK(t.is(169, 90, 255, 255, 255, 40)); // nothing of the red beside the element
        t.gl.set_gpu_effects(false); // through memory
        t.draw(dl);
        CHECK(t.same(0, 0, 260, 210, 1));
        t.gl.set_gpu_effects(true);
    }
    using K = FilterOp::Kind;
    const FilterList lists[] = {
        {op(K::Saturate, 1.8f), op(K::Blur, 12)}, {op(K::Blur, 12), op(K::Saturate, 1.8f)}, {op(K::Invert, 1)}, {op(K::Brightness, 2), op(K::Contrast, 0.5f), op(K::Grayscale, 0.4f)},
        {op(K::Blur, 3), op(K::HueRotate, 90), op(K::Blur, 9), op(K::Sepia, 0.7f)}, {op(K::Contrast, 3), op(K::Blur, 30), op(K::Blur, 5)},
    };
    for (const FilterList& filters : lists) {
        DisplayList dl;
        dl.fill_rect({0, 0, 100, 200}, Color::rgb(30, 90, 160));
        dl.fill_rect({120, 0, 60, 200}, Color::rgb(200, 120, 0));
        auto l = std::make_shared<LayerParams>();
        l->filters = filters;
        DrawCmd c;
        c.op = DrawOp::Backdrop;
        c.rect = {40, 40, 130, 100};
        c.radii = CornerRadii::uniform(16);
        c.blur = total_blur(filters);
        c.opacity = 0.8f;
        c.layer = l;
        dl.cmds.push_back(c);
        for (const bool on : {true, false}) {
            t.gl.set_gpu_effects(on);
            t.draw(dl);
            CHECK(t.same(0, 0, 260, 210, 6)); // software rounds after each step, which saturate() makes larger
        }
        t.gl.set_gpu_effects(true);
    }
}

// What moves, fades or turns in a layer of its own keeps its picture, and looks as in the page where it stands still
// Clips have the edges of the software drawing, in the window and in the picture of a layer
void test_gl_smooth_clips(Both& t) {
    const auto star = [] {
        auto g = std::make_shared<ClipGeo>();
        g->shape = ClipShape::Polygon;
        g->poly = {{420, 210}, {470, 390}, {330, 280}, {510, 280}, {370, 390}};
        return g;
    };
    const auto oval = [](float cx, float cy, float rx, float ry) {
        auto g = std::make_shared<ClipGeo>();
        g->shape = rx == ry ? ClipShape::Circle : ClipShape::Ellipse;
        g->cx = cx, g->cy = cy, g->rx = rx, g->ry = ry;
        return g;
    };
    for (const float opacity : {1.0f, 0.6f})
        for (const float scale : {1.0f, 1.37f}) {
            DisplayList dl;
            dl.fill_rect({0, 0, 640, 420}, Color::rgb(250, 240, 90));
            for (int i = 0; i < 20; ++i) dl.fill_rect({static_cast<float>(i) * 32.0f, 0, 16, 420}, Color::rgb(90, 140, 250));
            const float part = opacity < 1.0f ? 0.0f : 0.25f; // the picture of a layer goes to whole pixels
            const float m[6] = {scale, 0, 0, scale, 3.0f + part, 7.0f + 2.0f * part};
            DisplayList::push_transform_into(dl.cmds, m, {0, 0, 640, 420});
            if (opacity < 1.0f) dl.cmds.push_back(layer_cmd(opacity, BlendMode::Normal, {}));
            const Rect all{0, 0, 640, 420};
            dl.push_clip({20, 20, 180, 120}, 30.0f);
            dl.fill_rect(all, Color::rgb(10, 20, 30));
            DisplayList::push_clip_into(dl.cmds, {60, 10, 100, 90}, CornerRadii(8, 40, 20, 3)); // in another one, cut by it
            dl.fill_rect(all, Color::rgb(250, 60, 60));
            dl.pop_clip();
            dl.pop_clip();
            for (int i = 0; i < 6; ++i) { // more than the shaders take
                const float in = static_cast<float>(i) * 8.0f;
                dl.push_clip({430 + in, 20 + in, 200 - in * 2.0f, 150 - in * 2.0f}, 40.0f - in);
                dl.fill_rect(all, i & 1 ? Color::rgb(250, 250, 250) : Color::rgb(40, 40, 160));
            }
            for (int i = 0; i < 6; ++i) dl.pop_clip();
            DisplayList::push_clip_geo_into(dl.cmds, {330, 210, 180, 180}, star());
            dl.fill_rect(all, Color::rgb(20, 110, 20));
            dl.pop_clip();
            DisplayList::push_clip_geo_into(dl.cmds, {250, 20, 160, 160}, oval(330, 100, 80, 80));
            dl.fill_rect(all, Color::rgb(0, 0, 0));
            dl.pop_clip();
            DisplayList::push_clip_geo_into(dl.cmds, {20, 200, 260, 90}, oval(150, 245, 130, 45));
            dl.fill_rect(all, Color::rgb(255, 255, 255));
            dl.pop_clip();
            if (opacity < 1.0f) DisplayList::pop_layer_into(dl.cmds);
            DisplayList::pop_transform_into(dl.cmds);
            t.draw(dl);
            CHECK(t.same(0, 0, kGlW, kGlH, 4));
        }
}

// What goes on changing in a layer with opacity is drawn by OpenGL, with the pixels of the software drawing
void test_gl_drawn_layers(Both& t) {
    for (int step = 0; step < 4; ++step)
        for (const BlendMode blend : {BlendMode::Normal, BlendMode::Multiply}) {
            const float at = static_cast<float>(step) * 30.0f;
            DisplayList dl;
            dl.fill_rect({0, 0, 640, 420}, Color::rgb(230, 190, 40));
            MovingLayer own;
            own.own = OwnKind::Moves;
            std::vector<DrawCmd>& c = own.cmds;
            DisplayList::push_clip_into(c, {40, 20, 500, 380}, 24.0f); // around the layer
            c.push_back(layer_cmd(0.7f, blend, {}));
            DisplayList::fill_rect_into(c, {30, 10, 400, 300}, Color::rgb(20, 60, 150), 16.0f);
            DisplayList::push_clip_into(c, {60, 40, 200 + at, 100}, 20.0f);
            DisplayList::fill_rect_into(c, {0, 0, 640, 420}, Color::rgb(240, 240, 250));
            DisplayList::pop_clip_into(c);
            DrawCmd text;
            text.op = DrawOp::Text;
            text.rect = {80, 170, 300, 20};
            text.text = "Changing text, " + std::to_string(step);
            text.font_size = 15.0f;
            text.color = Color::white();
            c.push_back(text);
            c.push_back(layer_cmd(0.5f, BlendMode::Screen, {})); // one in the other
            DisplayList::fill_rect_into(c, {100 + at, 100, 200, 180}, Color::rgb(120, 40, 20));
            DisplayList::pop_layer_into(c);
            DisplayList::pop_layer_into(c);
            DisplayList::fill_rect_into(c, {500, 10, 100, 100}, Color::rgb(0, 90, 0)); // the clip is still there
            DisplayList::pop_clip_into(c);
            dl.layers.push_back(std::move(own));
            const uint64_t before = t.gl.layers_painted();
            t.draw(dl);
            CHECK((t.gl.layers_painted() > before) == (blend == BlendMode::Normal)); // the blending is not in the picture
            CHECK(t.same(0, 0, kGlW, kGlH, 3));
            t.draw(dl); // the picture that is kept
            CHECK(t.same(0, 0, kGlW, kGlH, 3));
        }
}

void test_gl_changing_layers(Both& t) {
    struct Look { float x = 0.0f, y = 0.0f, opacity = 1.0f, scale = 1.0f; OwnKind own = OwnKind::Plain; };
    const auto list = [](const Look& l) {
        DisplayList dl;
        dl.fill_rect({0, 0, 640, 420}, Color::rgb(230, 190, 40));
        std::vector<DrawCmd> c;
        if (l.scale != 1.0f) {
            const float m[6] = {l.scale, 0, 0, l.scale, 200 * (1 - l.scale), 150 * (1 - l.scale)};
            DisplayList::push_transform_into(c, m, {100, 100, 200, 100});
        }
        if (l.opacity < 1.0f) c.push_back(layer_cmd(l.opacity, BlendMode::Normal, {}));
        DisplayList::fill_rect_into(c, {100.3f + l.x, 100.3f + l.y, 200, 100}, Color::rgb(20, 60, 150), 8.0f);
        for (int i = 0; i < 4; ++i) {
            DrawCmd text;
            text.op = DrawOp::Text;
            text.rect = {110.4f + l.x, 105.6f + l.y + 21.3f * static_cast<float>(i), 180, 20};
            text.text = "Moving text, 1234";
            text.font_size = 15.0f;
            text.color = Color::white();
            c.push_back(text);
        }
        if (l.opacity < 1.0f) DisplayList::pop_layer_into(c);
        if (l.scale != 1.0f) DisplayList::pop_transform_into(c);
        if (l.own == OwnKind::None) {
            dl.cmds.insert(dl.cmds.end(), c.begin(), c.end());
        } else {
            MovingLayer own;
            own.own = l.own;
            own.cmds = std::move(c);
            dl.layers.push_back(std::move(own));
        }
        return dl;
    };
    const auto painted = [&](const Look& l) {
        const uint64_t before = t.gl.layers_painted();
        t.draw(list(l));
        return t.gl.layers_painted() - before;
    };
    for (const float opacity : {1.0f, 0.99f, 0.5f})
        for (const float x : {0.0f, 0.4f, 7.0f, 7.45f}) { // text as in the tiles, which software paints
            painted({x, -x, opacity});
            CHECK(t.same(0, 0, kGlW, kGlH, 2));
        }
    for (int i = 1; i < 4; ++i) { // by whole pixels from a place between two
        painted({0.45f + 3.0f * static_cast<float>(i), static_cast<float>(i), 1.0f, 1.0f, OwnKind::Moves});
        CHECK(t.same(0, 0, kGlW, kGlH, 2));
    }
    // Half a pixel further the same picture is used, and for a page that does not move on another one
    for (int i = 0; i < 30; ++i) CHECK(painted({0.37f * static_cast<float>(i), 1000.0f / 64.0f * static_cast<float>(i % 7), 0.02f * static_cast<float>(i) + 0.1f, 1.0f, OwnKind::Moves}) == 0);
    CHECK(painted({0.25f, 0.0f, 0.3f, 1.0f, OwnKind::None}) == 1);
    CHECK(t.same(0, 0, kGlW, kGlH, 2));
    CHECK(painted({12.25f, 5.0f, 0.3f, 1.0f, OwnKind::None}) == 0);
    CHECK(t.same(0, 0, kGlW, kGlH, 2));
    // A few pictures for all sizes
    uint64_t sizes = 0;
    for (int i = 0; i <= 40; ++i) {
        sizes += painted({0, 0, 0.8f, 0.5f + static_cast<float>(i) * 0.03f, OwnKind::Scales});
        const float s = 0.5f + static_cast<float>(i) * 0.03f; // right of the text
        CHECK(t.same(200 + static_cast<int>(65 * s), 150 - static_cast<int>(30 * s), 200 + static_cast<int>(85 * s), 150 + static_cast<int>(30 * s), 3));
    }
    CHECK(sizes >= 2 && sizes <= 4);
    painted({0, 0, 0.8f, 1.0f, OwnKind::Scales}); // with the size that it has without the transform
    CHECK(t.same(0, 0, kGlW, kGlH, 2));
    CHECK(painted({5000, 0, 0.33f, 1.0f, OwnKind::None}) == 0); // not in the window
    // The same content in other places shares one picture, unless the filters differ
    DisplayList dots;
    for (int i = 0; i < 300; ++i) {
        dots.cmds.push_back(layer_cmd(0.5f, BlendMode::Normal, {}));
        DisplayList::fill_rect_into(dots.cmds, {static_cast<float>(i % 30) * 20.0f, static_cast<float>(i / 30) * 30.0f, 12, 12}, Color::rgb(90, 20, 120), 6.0f);
        DisplayList::pop_layer_into(dots.cmds);
    }
    const uint64_t before = t.gl.layers_painted();
    t.draw(dots);
    CHECK(t.gl.layers_painted() - before == 1 && t.same(0, 0, kGlW, kGlH, 2));
}

// Filters of a layer run on the GPU from its content, which stays the same while they are animated
void test_gl_filtered_layers(Both& t) {
    using K = FilterOp::Kind;
    const auto list = [](const FilterList& filters, float opacity, BlendMode blend, float turn, float dx) {
        DisplayList dl;
        dl.fill_rect({0, 0, 220, 420}, Color::rgb(30, 90, 160));
        dl.fill_rect({220, 0, 420, 420}, Color::rgb(230, 190, 40));
        if (turn != 0.0f) {
            const float m[6] = {1.2f, turn, -turn, 1.2f, 20, -60};
            DisplayList::push_transform_into(dl.cmds, m, {100, 100, 300, 200});
        }
        DisplayList::push_clip_into(dl.cmds, {60, 50, 380, 300}, 12.0f);
        dl.cmds.push_back(layer_cmd(opacity, blend, filters));
        DisplayList::fill_rect_into(dl.cmds, {100 + dx, 100, 160, 90}, Color::rgb(200, 30, 60));
        DisplayList::fill_rect_into(dl.cmds, {180 + dx, 140, 140, 120}, Color::rgba(20, 160, 90, 150), 20.0f);
        DisplayList::fill_rect_into(dl.cmds, {300 + dx, 90, 3, 200}, Color::white());
        DisplayList::pop_layer_into(dl.cmds);
        DisplayList::pop_clip_into(dl.cmds);
        if (turn != 0.0f) DisplayList::pop_transform_into(dl.cmds);
        return dl;
    };
    const auto shadow = [](float dx, float dy, float sigma) {
        FilterOp o = op(K::DropShadow, sigma);
        o.dx = dx, o.dy = dy, o.color = Color::rgba(40, 10, 90, 190);
        return o;
    };
    const FilterList lists[] = {{op(K::Blur, 1.3f)}, {op(K::Blur, 6)}, {op(K::Blur, 25)}, {op(K::Invert, 1), op(K::Blur, 9), op(K::Opacity, 0.6f)},
                                {op(K::Sepia, 0.8f), op(K::Brightness, 1.4f)}, {op(K::Blur, 3), op(K::HueRotate, 120), op(K::Blur, 12)},
                                {shadow(14, -9, 0)}, {shadow(-20, 12, 5)}, {op(K::Blur, 2), shadow(6, 30, 11), op(K::Contrast, 0.7f)}, {shadow(4, 4, 3), shadow(-40, 0, 8)}};
    for (const FilterList& filters : lists)
        for (const bool on : {true, false}) {
            t.gl.set_gpu_effects(on);
            t.draw(list(filters, 1.0f, BlendMode::Normal, 0.0f, 0.0f));
            CHECK(t.same(0, 0, kGlW, kGlH, 3));
            t.draw(list(filters, 0.7f, BlendMode::Multiply, 0.0f, 0.0f));
            CHECK(t.same(0, 0, kGlW, kGlH, 3));
            t.draw(list(filters, 0.7f, BlendMode::Normal, 0.3f, 0.0f));
            CHECK(t.same(180, 130, 300, 300, 6)); // sampled at an angle
        }
    t.gl.set_gpu_effects(true);
    uint64_t painted = t.gl.layers_painted();
    for (int i = 0; i < 40; ++i) {
        t.draw(list({op(K::Blur, 2.0f + static_cast<float>(i) * 0.7f)}, 1.0f, BlendMode::Normal, 0.0f, 7.5f));
        CHECK(t.same(0, 0, kGlW, kGlH, 3));
    }
    CHECK(t.gl.layers_painted() - painted == 1);
    painted = t.gl.layers_painted();
    for (int i = 0; i < 10; ++i) { // so does a shadow that moves
        t.draw(list({shadow(static_cast<float>(i) * 3.0f, 8, 2.0f + static_cast<float>(i))}, 1.0f, BlendMode::Normal, 0.0f, 7.5f));
        CHECK(t.same(0, 0, kGlW, kGlH, 3));
    }
    CHECK(t.gl.layers_painted() == painted); // the content is the one of the blurs
    // Left to itself it starts in C++, which paints the layer for each sigma, and goes over to shaders
    GlRenderer fresh;
    CHECK(fresh.init());
    int frames = 0;
    for (uint64_t before = ~0ull; before != fresh.layers_painted() && frames < 3000; ++frames) {
        before = fresh.layers_painted();
        fresh.render(list({op(K::Blur, 2.0f + static_cast<float>(frames) * 0.01f)}, 1.0f, BlendMode::Normal, 0.0f, 9.0f), t.fonts, kGlW, kGlH);
    }
    CHECK(frames > 1 && frames < 3000);
    fresh.shutdown();
    // Results that do not fit into the limit of the library: drawn through C++, not left out
    painted = t.gl.layers_painted();
    DisplayList many;
    for (int i = 0; i < 260; ++i) {
        many.cmds.push_back(layer_cmd(1.0f, BlendMode::Normal, {op(K::Blur, 1.0f + static_cast<float>(i % 7) * 0.1f)}));
        DisplayList::fill_rect_into(many.cmds, {static_cast<float>(i), 20, 300, 300}, Color::rgba(static_cast<uint8_t>(i), 90, 20, 120));
        DisplayList::pop_layer_into(many.cmds);
    }
    t.draw(many);
    CHECK(t.same(0, 0, kGlW, kGlH, 8)); // 260 roundings on top of each other
    CHECK(t.gl.layers_painted() - painted > 260);
}

void test_gl_elliptical_radii(Both& t) {
    DisplayList dl;
    const CornerRadii oval{50, 50, 50, 50, 20, 20, 20, 20}, mixed{40, 10, 0, 30, 10, 20, 0, 25};
    DisplayList::fill_rect_into(dl.cmds, {10, 10, 100, 40}, Color::rgb(0, 102, 102), oval);
    DisplayList::fill_rect_into(dl.cmds, {130, 10, 100, 50}, Color::rgb(0, 102, 102), mixed);
    DrawCmd b;
    b.op = DrawOp::BorderRect;
    b.rect = {10, 70, 100, 40};
    b.radii = oval;
    b.bt = b.br = b.bb = b.bl = 6.0f;
    b.ct = b.cr = b.cb = b.cl = Color::rgb(200, 40, 40);
    dl.cmds.push_back(b);
    b.rect = {130, 70, 100, 50};
    b.radii = mixed;
    b.cr = Color::rgb(0, 0, 200);
    dl.cmds.push_back(b);
    DisplayList::push_clip_into(dl.cmds, {10, 130, 100, 40}, oval);
    DisplayList::fill_rect_into(dl.cmds, {10, 130, 100, 40}, Color::rgb(40, 80, 200), 0.0f);
    DisplayList::pop_clip_into(dl.cmds);
    t.draw(dl);
    CHECK(t.is(20, 15, 255, 255, 255) && t.is(60, 11, 0, 102, 102));
    CHECK(t.is(20, 75, 255, 255, 255) && t.is(60, 73, 200, 40, 40) && t.is(60, 90, 255, 255, 255));
    CHECK(t.is(20, 135, 255, 255, 255) && t.is(60, 131, 40, 80, 200));
    CHECK(t.same(0, 0, kGlW, 128, 8)); // the stencil of a clip has hard edges
}

void test_gl_per_corner_radii(Both& t) {
    DisplayList dl;
    DisplayList::fill_rect_into(dl.cmds, {10, 10, 100, 50}, Color::rgb(0, 102, 102), CornerRadii{16, 16, 0, 0});
    DrawCmd b;
    b.op = DrawOp::BorderRect;
    b.rect = {130, 10, 100, 50};
    b.radii = {16, 0, 16, 0};
    b.bt = b.br = b.bb = b.bl = 4.0f;
    b.ct = b.cr = b.cb = b.cl = Color::rgb(200, 40, 40);
    dl.cmds.push_back(b);
    DisplayList::push_clip_into(dl.cmds, {10, 80, 100, 50}, CornerRadii{16, 0, 0, 0});
    DisplayList::fill_rect_into(dl.cmds, {10, 80, 100, 50}, Color::rgb(40, 80, 200), 0.0f);
    DisplayList::pop_clip_into(dl.cmds);
    t.draw(dl);
    // FillRect: TL & TR rounded (background white), BL & BR opaque teal
    CHECK(t.is(10, 10, 255, 255, 255));
    CHECK(t.is(109, 10, 255, 255, 255));
    CHECK(t.is(10, 59, 0, 102, 102));
    CHECK(t.is(109, 59, 0, 102, 102));
    // BorderRect: TL & BR rounded (outer corners white), TR & BL square (red)
    CHECK(t.is(130, 10, 255, 255, 255));
    CHECK(t.is(229, 10, 200, 40, 40));
    CHECK(t.is(229, 59, 255, 255, 255));
    CHECK(t.is(130, 59, 200, 40, 40));
    // PushClip: only TL rounded
    CHECK(t.is(10, 80, 255, 255, 255));
    CHECK(t.is(12, 82, 255, 255, 255));
    CHECK(t.is(26, 96, 40, 80, 200));
    CHECK(t.is(109, 80, 40, 80, 200));
    CHECK(t.is(10, 129, 40, 80, 200));
    CHECK(t.is(109, 129, 40, 80, 200));
    CHECK(t.same(0, 0, 240, 140, 4));
}

// Regression test for Crates.io UnoCSS/Iconify CSS `mask` / `-webkit-mask` SVG data-URI icons.
void test_css_svg_mask_icons() {
    // 1. URL-encoded SVG mask: centered 12x12 square inside 24x24 viewBox scaled to 40x40.
    //    Corners must stay white (masked out), center must be tinted with background-color (currentColor).
    // 2. Base64 SVG mask with stroke-only ring (heroicons pattern): center transparent, ring tinted red.
    // 3. `mask: none` restores full solid background fill.
    Page p(R"HTML(<style>
        .i-test\:box {
            --un-icon: url("data:image/svg+xml;utf8,%3Csvg viewBox='0 0 24 24' width='1em' height='1em' xmlns='http%3A%2F%2Fwww.w3.org%2F2000%2Fsvg'%3E%3Cpath fill='currentColor' d='M6 6h12v12H6z'/%3E%3C/svg%3E");
            -webkit-mask: var(--un-icon) no-repeat;
            mask: var(--un-icon) no-repeat;
            background-color: currentColor;
            -webkit-mask-size: 100% 100%;
            mask-size: 100% 100%;
            display: inline-block;
            width: 40px;
            height: 40px;
            color: #203040;
        }
        .ring {
            /* <svg viewBox="0 0 24 24" xmlns="http://www.w3.org/2000/svg"><circle cx="12" cy="12" r="8" fill="none" stroke="currentColor" stroke-width="4"/></svg> */
            mask: url("data:image/svg+xml;base64,PHN2ZyB2aWV3Qm94PSIwIDAgMjQgMjQiIHhtbG5zPSJodHRwOi8vd3d3LnczLm9yZy8yMDAwL3N2ZyI+PGNpcmNsZSBjeD0iMTIiIGN5PSIxMiIgcj0iOCIgZmlsbD0ibm9uZSIgc3Ryb2tlPSJjdXJyZW50Q29sb3IiIHN0cm9rZS13aWR0aD0iNCIvPjwvc3ZnPg==") no-repeat;
            mask-size: 100% 100%;
            background-color: #cc2222;
            display: inline-block;
            width: 40px;
            height: 40px;
        }
        .solid {
            mask: none;
            color: #108020;
        }
    </style>
    <div style="display:flex;gap:10px">
        <span class="i-test:box"></span>
        <span class="ring"></span>
        <span class="i-test:box solid"></span>
    </div>)HTML", 200, 80);
    // Box 1 (0..40): outer margin white, inner square #203040 (32,48,64)
    CHECK(p.is(2, 2, 255, 255, 255));
    CHECK(p.is(37, 37, 255, 255, 255));
    CHECK(p.is(20, 20, 32, 48, 64));
    // Box 2 (50..90): corners white, center hole white, stroke ring at x=50+20, y=6 red #cc2222 (204,34,34)
    CHECK(p.is(52, 2, 255, 255, 255));
    CHECK(p.is(70, 20, 255, 255, 255));
    CHECK(p.is(70, 7, 204, 34, 34, 8));
    // Box 3 (100..140): mask:none -> solid green #108020 (16,128,32) everywhere
    CHECK(p.is(102, 2, 16, 128, 32));
    CHECK(p.is(120, 20, 16, 128, 32));
}

// Masks apply to everything a box paints, with all layers, sizes and operators of CSS Masking 1.
void test_css_masks() {
    // <svg viewBox="0 0 10 10"><rect width="5" height="10"/></svg>: the left half
    const std::string half = "url(\"data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 10 10'%3E%3Crect width='5' height='10'/%3E%3C/svg%3E\")";
    auto boxes = [&](const std::vector<std::string>& css, const std::string& content = "") {
        std::string html = "<style>body>div{width:40px;height:40px;background:#00f;margin-bottom:10px}</style>";
        for (const std::string& c : css) html += "<div style='" + c + "'>" + content + "</div>";
        return html;
    };
    const std::string fade = "linear-gradient(90deg,#000 50%,transparent 50%)", down = "linear-gradient(#000 50%,transparent 50%)";
    // The whole box with children and overflowing content is masked, and a box without an image is gone
    Page p(boxes({"-webkit-mask-image:" + fade, "mask:" + down + ";background:none", "mask-image:url(nothing.png)", "mask:none", "mask:url(#shape)"},
                 "<p style='margin:0 0 0 -10px;width:60px;height:20px;background:#f00'></p>"), 200, 300);
    CHECK(p.is(10, 10, 255, 0, 0) && p.is(10, 30, 0, 0, 255) && p.is(30, 10, 255, 255, 255) && p.is(30, 30, 255, 255, 255));
    CHECK(p.is(10, 60, 255, 0, 0) && p.is(35, 60, 255, 0, 0) && p.is(45, 60, 255, 255, 255) && p.is(10, 80, 255, 255, 255));
    CHECK(p.is(10, 110, 255, 255, 255) && p.is(10, 130, 255, 255, 255));
    CHECK(p.is(45, 160, 255, 0, 0) && p.is(10, 180, 0, 0, 255));
    CHECK(p.is(45, 210, 255, 255, 255) && p.is(10, 230, 255, 255, 255)); // a reference to no <mask> hides it
    // Minified: no space after url(), escapes and brackets in it, calc() in calc() for the size; in `style` and in a sheet
    const std::string min = "mask:url(data:image/svg+xml,%3Csvg\\ xmlns=%27http://www.w3.org/2000/svg%27\\ viewBox=%270\\ 0\\ 9\\ 9%27%3E%3Cg\\ transform=%27translate\\(0\\)%27%3E%3Cpath\\ d=%27M0\\ 0h9v9H0z%27/%3E%3C/g%3E%3C/svg%3E)"
                            "no-repeat center/calc(20px - calc(6px + 4px))";
    for (const std::string& page : {boxes({min}), "<style>#m{" + min + "}</style>" + boxes({"'id='m"})}) {
        Page small(page, 100, 60);
        CHECK(small.is(20, 20, 0, 0, 255) && small.is(17, 17, 0, 0, 255) && small.is(5, 5, 255, 255, 255) && small.is(20, 30, 255, 255, 255) && small.is(30, 20, 255, 255, 255));
    }

    // calc() as the position, in masks and in backgrounds
    Page shifted(boxes({"mask:linear-gradient(#000,#000) no-repeat calc(10px) center/calc(100% - 20px) 100%", "background:linear-gradient(#f00,#f00) no-repeat calc(20px / 2) calc(0px)/20px 100%"}), 100, 100);
    CHECK(shifted.is(5, 20, 255, 255, 255) && shifted.is(15, 20, 0, 0, 255) && shifted.is(28, 20, 0, 0, 255) && shifted.is(35, 20, 255, 255, 255));
    CHECK(shifted.is(5, 70, 255, 255, 255) && shifted.is(15, 70, 255, 0, 0) && shifted.is(28, 70, 255, 0, 0) && shifted.is(35, 70, 255, 255, 255));

    // Size, position, repetition, origin and clip; the image is given in quotes, so the style is a rule
    std::string rules = "<style>div{width:40px;height:40px;background:#00f;margin-bottom:10px}";
    const std::vector<std::string> css = {
        "mask:" + half + " no-repeat 100% 0/20px",             // 20..30 x 0..20
        "mask:" + half + " space 0 0/16px 16px",               // cells at 0 and 24
        "mask:" + half + " round 0 0/15px",                    // three cells of 13.33
        "mask:" + half + " no-repeat right 10px bottom 0/10px", // 20..25 x 30..40
        "mask:" + half + " center/contain no-repeat;width:80px", // 20..40
        "padding:10px;width:20px;height:20px;mask:" + fade + " content-box", // 10..20 of the content
        "padding:10px;width:20px;height:20px;mask:" + fade + " content-box border-box no-repeat;mask-repeat:repeat",
    };
    for (size_t i = 0; i < css.size(); ++i) rules += ".m" + std::to_string(i) + "{" + css[i] + "}";
    rules += "</style>";
    for (size_t i = 0; i < css.size(); ++i) rules += "<div class=m" + std::to_string(i) + "></div>";
    Page g(rules, 200, 400);
    auto shown = [&](int x, int y, bool on) { return on ? g.is(x, y, 0, 0, 255) : g.is(x, y, 255, 255, 255); };
    CHECK(shown(25, 10, true) && shown(35, 10, false) && shown(15, 10, false) && shown(25, 25, false));
    CHECK(shown(4, 54, true) && shown(12, 54, false) && shown(20, 54, false) && shown(27, 54, true) && shown(27, 70, false) && shown(27, 80, true));
    CHECK(shown(3, 103, true) && shown(10, 103, false) && shown(16, 103, true) && shown(29, 135, true) && shown(37, 135, false));
    CHECK(shown(22, 185, true) && shown(27, 185, false) && shown(17, 185, false) && shown(22, 175, false));
    CHECK(shown(25, 220, true) && shown(38, 205, true) && shown(45, 220, false) && shown(10, 220, false));
    CHECK(shown(15, 270, true) && shown(25, 270, false) && shown(5, 270, false) && shown(15, 255, false));
    CHECK(shown(15, 320, true) && shown(25, 320, false) && shown(5, 320, false) && shown(33, 320, true) && shown(15, 303, true));

    // Operators, luminance, and a gradient with one stop as used for borders
    const std::string both = fade + "," + down;
    Page c(boxes({"mask:" + both, "mask:" + both + ";mask-composite:intersect", "mask:" + both + ";-webkit-mask-composite:source-out",
                  "mask:" + both + ";-webkit-mask-composite:xor", "mask:linear-gradient(90deg,#fff 50%,#000 50%) luminance",
                  "padding:5px;width:30px;height:30px;mask:linear-gradient(#fff 0 0) content-box,linear-gradient(#fff 0 0);mask-composite:exclude",
                  "opacity:.5;filter:invert(1);mask:" + fade}), 200, 400);
    auto quarters = [&](int y, bool tl, bool tr, bool bl, bool br) {
        auto on = [&](int px, int py, bool v) { return v ? c.is(px, py, 0, 0, 255) : c.is(px, py, 255, 255, 255); };
        return on(10, y + 10, tl) && on(30, y + 10, tr) && on(10, y + 30, bl) && on(30, y + 30, br);
    };
    CHECK(quarters(0, true, true, true, false));
    CHECK(quarters(50, true, false, false, false));
    CHECK(quarters(100, false, false, true, false));
    CHECK(quarters(150, false, true, true, false));
    CHECK(quarters(200, true, false, true, false));
    CHECK(c.is(2, 270, 0, 0, 255) && c.is(20, 270, 255, 255, 255) && c.is(37, 252, 0, 0, 255));
    CHECK(c.is(10, 320, 255, 255, 127) && c.is(30, 320, 255, 255, 255));

    // Relative addresses in a custom property belong to the style sheet that sets it
    const Stylesheet sheet = parse_css(":root{--icon:url(a/i.svg)} i{mask-image:var(--icon)}", 800.0f, 600.0f, "https://cdn.example/css/s.css");
    const auto doc = parse_html("<i>x</i>");
    const StyleMap styles = compute_styles(*doc, {sheet}, 800.0f, 600.0f);
    const ComputedStyle& st = styles.at(doc->get_elements_by_tag("i").at(0));
    CHECK(st.mask && st.mask->images.size() == 1 && st.mask->images[0].url == "https://cdn.example/css/a/i.svg");
}

// Many repetitions of a gradient come from an image of it; masks in a fixed box are drawn through a texture.
void test_gl_masks(Both& t) {
    const auto doc = parse_html(R"HTML(<!DOCTYPE html><style>body{margin:0}div{width:200px;height:100px;background:#00f}</style>
        <div style="mask:linear-gradient(90deg,#000 50%,transparent 50%) 0 0/10px 10px"></div>
        <div style="position:fixed;left:210px;top:0;mask:linear-gradient(#000 50%,transparent 50%)"><p style="margin:0;width:300px;height:20px;background:#f00"></p></div>)HTML");
    std::vector<Stylesheet> sheets;
    for (const Node* n : doc->get_elements_by_tag("style")) sheets.push_back(parse_css(n->text_content(), kGlW, kGlH));
    const StyleMap styles = compute_styles(*doc, sheets, kGlW, kGlH);
    const auto layout = compute_layout(*doc, styles, t.fonts, {}, kGlW, kGlH);
    DisplayList dl;
    build_display_list(layout.get(), dl);
    t.draw(dl);
    CHECK(t.is(2, 50, 0, 0, 255) && t.is(7, 50, 255, 255, 255) && t.is(192, 95, 0, 0, 255) && t.is(197, 95, 255, 255, 255));
    CHECK(t.is(220, 10, 255, 0, 0) && t.is(220, 40, 0, 0, 255) && t.is(220, 70, 255, 255, 255) && t.is(450, 10, 255, 255, 255));
    CHECK(t.same(0, 0, kGlW - 20, 120, 3));
}

// Regression test for Duolingo horizontal language carousel: CSS Flexbox L1 §4.5 automatic minimum size.
void test_flex_auto_min_size_carousel() {
    Page p(R"HTML(<style>
        .clip { width: 320px; overflow: hidden; }
        .track { display: flex; gap: 20px; list-style: none; margin: 0; padding: 0; }
        .item-link { display: flex; align-items: center; }
        .flag { width: 36px; height: 24px; margin-right: 10px; background: #2266cc; flex-shrink: 0; }
        .lbl { font-size: 15px; font-weight: 700; white-space: nowrap; }
        .shrink-row { display: flex; width: 120px; margin-top: 20px; }
        .opt-zero { min-width: 0; }
        .opt-scroll { overflow: hidden; }
        .pct-item { width: 100%; }
    </style>
    <div class="clip"><ul class="track">
        <li id="li0"><a class="item-link"><span class="flag"></span><span class="lbl">ENGLISH</span></a></li>
        <li id="li1"><a class="item-link"><span class="flag"></span><span class="lbl">SPANISH</span></a></li>
        <li id="li2"><a class="item-link"><span class="flag"></span><span class="lbl">FRENCH</span></a></li>
        <li id="li3"><a class="item-link"><span class="flag"></span><span class="lbl">GERMAN</span></a></li>
        <li id="li4"><a class="item-link"><span class="flag"></span><span class="lbl">ITALIAN</span></a></li>
        <li id="li5"><a class="item-link"><span class="flag"></span><span class="lbl">JAPANESE</span></a></li>
    </ul></div>
    <div class="shrink-row">
        <div id="sz" class="opt-zero">SUPERCALIFRAGILISTIC</div>
        <div id="so" class="opt-scroll">SUPERCALIFRAGILISTIC</div>
    </div>
    <div class="shrink-row">
        <div id="sp1" class="pct-item">Hi</div>
        <div id="sp2" style="width:60px">Go</div>
    </div>)HTML", 400, 200);
    const LayoutBox* root = p.b.layout_root();
    CHECK(root != nullptr);
    if (!root) return;
    const LayoutBox* prev = nullptr;
    for (int i = 0; i < 6; ++i) {
        std::string id = "li" + std::to_string(i);
        const LayoutBox* lb = root->find_box(p.b.document()->get_element_by_id(id));
        CHECK(lb != nullptr);
        if (!lb) continue;
        // Must preserve content-based minimum width (>= flag 46px + text > 80px), never collapse to ~1px
        CHECK(lb->border_box.w > 80.0f);
        if (prev) {
            CHECK(lb->border_box.x >= prev->border_box.x + prev->border_box.w + 19.0f);
        }
        prev = lb;
    }
    // Opt-outs: min-width:0 and overflow:hidden allow shrinking below min-content width
    const LayoutBox* sz = root->find_box(p.b.document()->get_element_by_id("sz"));
    const LayoutBox* so = root->find_box(p.b.document()->get_element_by_id("so"));
    CHECK(sz && so && sz->border_box.w < 70.0f && so->border_box.w < 70.0f);
    // Percentage width flex item shrinks down to content min-width (not stuck at 100% = 120px)
    const LayoutBox* sp1 = root->find_box(p.b.document()->get_element_by_id("sp1"));
    const LayoutBox* sp2 = root->find_box(p.b.document()->get_element_by_id("sp2"));
    CHECK(sp1 && sp2 && sp1->border_box.w < 100.0f && sp2->border_box.w >= 20.0f);
}

// Regression test: nested browsing contexts (<iframe>) have a transparent canvas by default
// per HTML §15.3.2 & CSS Backgrounds & Borders L3 §2.11.2, so dark parent pages show through
// transparent iframes instead of rendering an opaque white block.
void test_transparent_iframe_canvas() {
    Browser b(140, 140, true);
    b.load_html(R"HTML(<!DOCTYPE html><html><head><style>
        html, body { margin: 0; padding: 0; background: #000000; }
        iframe { display: block; border: 0; width: 120px; height: 40px; }
    </style></head><body>
    <iframe id="f1" srcdoc="<!doctype html><html><body style='margin:0'><div style='width:20px;height:20px;background:#ff8800'></div></body></html>"></iframe>
    <iframe id="f2" srcdoc="<!doctype html><html><body style='margin:0;background:#224488'></body></html>"></iframe>
    <iframe id="f3" srcdoc="<!doctype html><html><body style='margin:0'><div style='width:40px;height:40px;background:rgba(255,0,0,0.5)'></div></body></html>"></iframe>
    </body></html>)HTML", Url{});
    b.render_software();
    const auto& sw = b.software_renderer();
    auto px = [&](int x, int y) { return sw.pixels() + (static_cast<size_t>(y) * sw.width() + x) * 4u; };
    // f1 (y=0..40): top-left 20x20 is orange #ff8800; right side (x=60, y=20) MUST be black #000000 (not white!)
    CHECK(near_px(px(10, 10), 255, 136, 0, 3, "iframe_f1_box", 10, 10));
    CHECK(near_px(px(60, 20), 0, 0, 0, 3, "iframe_f1_bg", 60, 20));
    // f2 (y=40..80): explicit inner body background #224488 fills iframe
    CHECK(near_px(px(60, 60), 34, 68, 136, 3, "iframe_f2_bg", 60, 60));
    // f3 (y=80..120): semi-transparent inner box blends over black parent to ~(128, 0, 0); right side stays black
    CHECK(near_px(px(20, 100), 128, 0, 0, 4, "iframe_f3_alpha", 20, 100));
    CHECK(near_px(px(80, 100), 0, 0, 0, 3, "iframe_f3_bg", 80, 100));
    const_cast<Document*>(b.document())->on_node_destroyed = nullptr;
    // Top-level document with no explicit background still defaults to opaque white
    Browser top(32, 32, true);
    top.load_html("<!DOCTYPE html><html><body style='margin:0'></body></html>", Url{});
    top.render_software();
    const auto& tsw = top.software_renderer();
    const uint8_t* tp = tsw.pixels() + (16u * tsw.width() + 16u) * 4u;
    CHECK(near_px(tp, 255, 255, 255, 3, "toplevel_default_white", 16, 16));
    const_cast<Document*>(top.document())->on_node_destroyed = nullptr;
}

// Regression test for golem.de EULA gate rendering:
// 1. display:table with background:#fff + box-shadow must not duplicate box-shadow onto its
//    anonymous TableCell child (which previously darkened the white card to #b2b2b2).
// 2. white-space:nowrap inline span after normal-flow text wraps cleanly at the preceding space
//    instead of overflowing the container.
// 3. ::after pseudo-element background-image with 3-value `top 20px center/100%` position/size
//    is queued, decoded, and painted behind the card.
void test_golem_eula_gate_rendering() {
    Browser b(240, 200, true);
    const char* html = R"HTML(<!DOCTYPE html><html><head><style>
        html, body { margin: 0; padding: 0; background: #696969; }
        #wrap { position: relative; z-index: 1; width: 240px; height: 200px; }
        #wrap::after {
            content: ''; position: absolute; top: 0; right: 0; bottom: 0; left: 0; z-index: -1;
            background: no-repeat top 20px center/100% #696969 url("data:image/svg+xml,<svg xmlns='http://www.w3.org/2000/svg' width='240' height='180'><rect width='240' height='180' fill='%23228833'/></svg>");
        }
        .card {
            display: table; margin: 30px auto 0; width: 160px; background: #ffffff;
            border-radius: 12px; box-shadow: 0 0 8px 0 rgba(0, 0, 0, 0.3);
        }
        .col { width: 120px; padding: 8px; font-size: 14px; }
        .nw { white-space: nowrap; }
    </style></head><body>
    <div id="wrap">
        <div class="card">
            <div class="col" id="col">see our link <span class="nw" id="nw">Cookies &amp; Tracking</span> end</div>
        </div>
    </div>
    </body></html>)HTML";
    b.load_html(html, Url{});
    b.render_software();
    const auto& sw = b.software_renderer();
    auto px = [&](int x, int y) { return sw.pixels() + (static_cast<size_t>(y) * sw.width() + x) * 4u; };

    // 1. Inside .card (x=120, y=60..90 where there's no text, or bottom-right corner x=185, y=80):
    //    MUST be pure white (255,255,255), NOT darkened to ~178 by duplicated box-shadow!
    CHECK(near_px(px(185, 50), 255, 255, 255, 3, "table_card_white", 185, 50));

    // 2. ::after background-image (green #228833) starts at y=20 (`top 20px center/100%`):
    //    y=10 (above 20px offset) is dimgray #696969 (105,105,105); y=150 (outside card) is green #228833 (34,136,51).
    CHECK(near_px(px(15, 10), 105, 105, 105, 3, "after_above_offset", 15, 10));
    CHECK(near_px(px(15, 150), 34, 136, 51, 5, "after_bg_image", 15, 150));

    // 3. Inline nowrap span inside #col (width 120px) wraps onto a second line instead of overflowing right:
    const LayoutBox* col = b.layout_root() ? b.layout_root()->find_box(b.document()->get_element_by_id("col")) : nullptr;
    CHECK(col != nullptr);
    if (col) {
        bool found_nw_wrapped = false;
        float first_y = -1.0f;
        for (const auto& run : col->inline_runs) {
            if (first_y < 0.0f) first_y = run.rect.y;
            if (run.text.find("Cookies") != std::string::npos) {
                found_nw_wrapped = (run.rect.y > first_y + 2.0f) &&
                                   (run.rect.x + run.rect.w <= col->content_box.x + col->content_box.w + 25.0f);
            }
        }
        CHECK(found_nw_wrapped);
    }
    const_cast<Document*>(b.document())->on_node_destroyed = nullptr;
}

void test_grid_named_lines() {
    auto near_f = [](float a, float b, float tol = 1.5f) { return std::fabs(a - b) <= tol; };

    // 1. golem.de-style named-line layout: [full-start] 1fr [content-start main-start] 400px [content-end main-end] 1fr [full-end]
    {
        Browser b(800, 300, true);
        const char* html = R"HTML(<!doctype html><html><head><style>
            * { margin: 0; padding: 0; box-sizing: border-box; }
            .page {
                display: grid;
                width: 800px;
                grid-template-columns: [full-start] 1fr [content-start main-start] 400px [content-end main-end] 1fr [full-end];
            }
            #hero    { grid-column: full-start / full-end; height: 40px; background: #e02020; }
            #article { grid-column: content; height: 40px; background: #2040e0; }
            #bleed   { grid-column: main-start / full-end; height: 40px; background: #20b040; }
            #fulls   { grid-column: full; height: 40px; background: #c08010; }
        </style></head><body>
            <div class="page">
                <div id="hero"></div>
                <div id="article"></div>
                <div id="bleed"></div>
                <div id="fulls"></div>
            </div>
        </body></html>)HTML";
        b.load_html(html, Url{});
        b.render_software();
        auto box_of = [&](const char* id) -> const LayoutBox* {
            return b.layout_root() ? b.layout_root()->find_box(b.document()->get_element_by_id(id)) : nullptr;
        };
        const LayoutBox* hero = box_of("hero");
        const LayoutBox* article = box_of("article");
        const LayoutBox* bleed = box_of("bleed");
        const LayoutBox* fulls = box_of("fulls");
        CHECK(hero && near_f(hero->border_box.x, 0.0f) && near_f(hero->border_box.w, 800.0f));
        CHECK(article && near_f(article->border_box.x, 200.0f) && near_f(article->border_box.w, 400.0f));
        CHECK(bleed && near_f(bleed->border_box.x, 200.0f) && near_f(bleed->border_box.w, 600.0f));
        CHECK(fulls && near_f(fulls->border_box.x, 0.0f) && near_f(fulls->border_box.w, 800.0f));

        const auto& sw = b.software_renderer();
        auto px = [&](int x, int y) { return sw.pixels() + (static_cast<size_t>(y) * sw.width() + x) * 4u; };
        CHECK(near_px(px(50, 20), 224, 32, 32, 2, "hero_left", 50, 20));
        CHECK(near_px(px(400, 20), 224, 32, 32, 2, "hero_mid", 400, 20));
        CHECK(near_px(px(750, 20), 224, 32, 32, 2, "hero_right", 750, 20));
        CHECK(near_px(px(100, 60), 255, 255, 255, 2, "article_margin_l", 100, 60));
        CHECK(near_px(px(400, 60), 32, 64, 224, 2, "article_mid", 400, 60));
        CHECK(near_px(px(700, 60), 255, 255, 255, 2, "article_margin_r", 700, 60));
        CHECK(near_px(px(700, 100), 32, 176, 64, 2, "bleed_right", 700, 100));
        const_cast<Document*>(b.document())->on_node_destroyed = nullptr;
    }

    // 2. Repeated named lines (fixed repeat & auto-fill), Nth named line, negative named line, and `span N name`
    {
        Browser b(440, 300, true);
        const char* html = R"HTML(<!doctype html><html><head><style>
            * { margin: 0; padding: 0; box-sizing: border-box; }
            .rep { display: grid; width: 400px; grid-template-columns: repeat(4, [col-start] 100px [col-end]); }
            #r1 { grid-column: col-start 2 / col-end 3; height: 20px; }
            #r2 { grid-column: col-start 1 / span 2 col-end; height: 20px; }
            #r3 { grid-column: span 2 col-start / col-end 4; height: 20px; }
            #r4 { grid-column: col-start -1; height: 20px; }
            .af { display: grid; width: 350px; grid-template-columns: repeat(auto-fill, [c-start] 100px [c-end]); }
            #af1 { grid-column: c-start 2 / c-end 3; height: 20px; }
        </style></head><body>
            <div class="rep"><div id="r1"></div><div id="r2"></div><div id="r3"></div><div id="r4"></div></div>
            <div class="af"><div id="af1"></div></div>
        </body></html>)HTML";
        b.load_html(html, Url{});
        auto box_of = [&](const char* id) -> const LayoutBox* {
            return b.layout_root() ? b.layout_root()->find_box(b.document()->get_element_by_id(id)) : nullptr;
        };
        const LayoutBox* r1 = box_of("r1");
        const LayoutBox* r2 = box_of("r2");
        const LayoutBox* r3 = box_of("r3");
        const LayoutBox* r4 = box_of("r4");
        const LayoutBox* af1 = box_of("af1");
        CHECK(r1 && near_f(r1->border_box.x, 100.0f) && near_f(r1->border_box.w, 200.0f));
        CHECK(r2 && near_f(r2->border_box.x, 0.0f) && near_f(r2->border_box.w, 200.0f));
        CHECK(r3 && near_f(r3->border_box.x, 200.0f) && near_f(r3->border_box.w, 200.0f));
        CHECK(r4 && near_f(r4->border_box.x, 300.0f) && near_f(r4->border_box.w, 100.0f));
        CHECK(af1 && near_f(af1->border_box.x, 100.0f) && near_f(af1->border_box.w, 200.0f));
        const_cast<Document*>(b.document())->on_node_destroyed = nullptr;
    }

    // 3. Implicit <area-name>-start / <area-name>-end from grid-template-areas + named row lines
    {
        Browser b(440, 200, true);
        const char* html = R"HTML(<!doctype html><html><head><style>
            * { margin: 0; padding: 0; box-sizing: border-box; }
            .ag {
                display: grid; width: 400px;
                grid-template-columns: 100px 200px 100px;
                grid-template-rows: [top] 40px [mid] 60px [bot];
                grid-template-areas: "hdr hdr side" "nav main side";
            }
            #a1 { grid-column: hdr-start / main-end; grid-row: top / mid; }
            #a2 { grid-area: side; }
            #a3 { grid-column: nav-start / span side-end; grid-row: nav-start / bot; }
        </style></head><body>
            <div class="ag"><div id="a1"></div><div id="a2"></div><div id="a3"></div></div>
        </body></html>)HTML";
        b.load_html(html, Url{});
        auto box_of = [&](const char* id) -> const LayoutBox* {
            return b.layout_root() ? b.layout_root()->find_box(b.document()->get_element_by_id(id)) : nullptr;
        };
        const LayoutBox* a1 = box_of("a1");
        const LayoutBox* a2 = box_of("a2");
        const LayoutBox* a3 = box_of("a3");
        CHECK(a1 && near_f(a1->border_box.x, 0.0f) && near_f(a1->border_box.w, 300.0f) &&
              near_f(a1->border_box.y, 0.0f) && near_f(a1->border_box.h, 40.0f));
        CHECK(a2 && near_f(a2->border_box.x, 300.0f) && near_f(a2->border_box.w, 100.0f) &&
              near_f(a2->border_box.y, 0.0f) && near_f(a2->border_box.h, 100.0f));
        CHECK(a3 && near_f(a3->border_box.x, 0.0f) && near_f(a3->border_box.w, 400.0f) &&
              near_f(a3->border_box.y, 40.0f) && near_f(a3->border_box.h, 60.0f));
        const_cast<Document*>(b.document())->on_node_destroyed = nullptr;
    }
}

void test_multicol_layout() {
    auto near_f = [](float a, float b, float tol = 1.5f) { return std::fabs(a - b) <= tol; };

    // 1. Balanced 3-column layout + column-span: all + vertical column-rule rendering
    {
        Browser b(660, 260, true);
        const char* html = R"HTML(<!doctype html><html><head><style>
            * { margin: 0; padding: 0; box-sizing: border-box; }
            #mc {
                width: 640px;
                column-count: 3;
                column-gap: 20px;
                column-rule: 4px solid #ff0000;
            }
            .blk { height: 40px; background: #2060e0; break-inside: avoid; }
            #spanner { column-span: all; height: 30px; background: #00aa00; }
        </style></head><body>
            <div id="mc">
                <div id="s1a" class="blk"></div>
                <div id="s1b" class="blk"></div>
                <div id="spanner"></div>
                <div id="s2a" class="blk"></div>
                <div id="s2b" class="blk"></div>
                <div id="s2c" class="blk"></div>
            </div>
        </body></html>)HTML";
        b.load_html(html, Url{});
        b.render_software();
        auto box_of = [&](const char* id) -> const LayoutBox* {
            return b.layout_root() ? b.layout_root()->find_box(b.document()->get_element_by_id(id)) : nullptr;
        };
        const LayoutBox* mc = box_of("mc");
        const LayoutBox* s1a = box_of("s1a");
        const LayoutBox* s1b = box_of("s1b");
        const LayoutBox* sp = box_of("spanner");
        const LayoutBox* s2a = box_of("s2a");
        const LayoutBox* s2b = box_of("s2b");
        const LayoutBox* s2c = box_of("s2c");

        // Column width = (640 - 2*20) / 3 = 200px; gaps at [200..220] and [420..440]
        CHECK(mc && near_f(mc->border_box.h, 110.0f));
        CHECK(s1a && near_f(s1a->border_box.x, 0.0f) && near_f(s1a->border_box.w, 200.0f) && near_f(s1a->border_box.y, 0.0f));
        CHECK(s1b && near_f(s1b->border_box.x, 220.0f) && near_f(s1b->border_box.w, 200.0f) && near_f(s1b->border_box.y, 0.0f));
        CHECK(sp && near_f(sp->border_box.x, 0.0f) && near_f(sp->border_box.w, 640.0f) && near_f(sp->border_box.y, 40.0f));
        CHECK(s2a && near_f(s2a->border_box.x, 0.0f) && near_f(s2a->border_box.y, 70.0f));
        CHECK(s2b && near_f(s2b->border_box.x, 220.0f) && near_f(s2b->border_box.y, 70.0f));
        CHECK(s2c && near_f(s2c->border_box.x, 440.0f) && near_f(s2c->border_box.y, 70.0f));

        const auto& sw = b.software_renderer();
        auto px = [&](int x, int y) { return sw.pixels() + (static_cast<size_t>(y) * sw.width() + x) * 4u; };
        // Segment 1 has 2 populated columns -> rule at x=210 (red), NO rule at x=430 (white)
        CHECK(near_px(px(210, 20), 255, 0, 0, 2, "mc_seg1_rule1", 210, 20));
        CHECK(near_px(px(203, 20), 255, 255, 255, 2, "mc_seg1_gap_l", 203, 20));
        CHECK(near_px(px(430, 20), 255, 255, 255, 2, "mc_seg1_no_rule2", 430, 20));
        // Spanner spans full width: green across gap x=210 (no rule crossing spanner)
        CHECK(near_px(px(210, 55), 0, 170, 0, 2, "mc_spanner_green", 210, 55));
        // Segment 2 has 3 populated columns -> rules at both x=210 and x=430
        CHECK(near_px(px(210, 90), 255, 0, 0, 2, "mc_seg2_rule1", 210, 90));
        CHECK(near_px(px(430, 90), 255, 0, 0, 2, "mc_seg2_rule2", 430, 90));
        const_cast<Document*>(b.document())->on_node_destroyed = nullptr;
    }

    // 2. `columns` shorthand (`column-width` + `column-count`), `break-inside: avoid`, and multi-column text flow
    {
        Browser b(440, 320, true);
        const char* html = R"HTML(<!doctype html><html><head><style>
            * { margin: 0; padding: 0; box-sizing: border-box; }
            #mc2 { width: 420px; columns: 180px 3; column-gap: 20px; }
            #k1, #k2 { height: 30px; }
            #k3 { break-inside: avoid; height: 80px; }
            #k4 { height: 20px; }
            #txtcol { width: 320px; column-count: 2; column-gap: 20px; font-size: 16px; line-height: 20px; }
        </style></head><body>
            <div id="mc2">
                <div id="k1"></div>
                <div id="k2"></div>
                <div id="k3"></div>
                <div id="k4"></div>
            </div>
            <div id="txtcol">
                <p>Alpha beta gamma delta epsilon zeta eta theta iota kappa lambda mu nu xi omicron pi rho sigma tau upsilon phi chi psi omega.</p>
            </div>
        </body></html>)HTML";
        b.load_html(html, Url{});
        auto box_of = [&](const char* id) -> const LayoutBox* {
            return b.layout_root() ? b.layout_root()->find_box(b.document()->get_element_by_id(id)) : nullptr;
        };
        const LayoutBox* mc2 = box_of("mc2");
        const LayoutBox* k1 = box_of("k1");
        const LayoutBox* k2 = box_of("k2");
        const LayoutBox* k3 = box_of("k3");
        const LayoutBox* k4 = box_of("k4");
        // floor((420 + 20) / (180 + 20)) = 2 => N = min(3, 2) = 2, W = 200px
        CHECK(mc2 && near_f(mc2->border_box.h, 100.0f));
        CHECK(k1 && near_f(k1->border_box.x, 0.0f) && near_f(k1->border_box.w, 200.0f) && near_f(k1->border_box.y, 0.0f));
        CHECK(k2 && near_f(k2->border_box.x, 0.0f) && near_f(k2->border_box.y, 30.0f));
        CHECK(k3 && near_f(k3->border_box.x, 220.0f) && near_f(k3->border_box.w, 200.0f) &&
              near_f(k3->border_box.y, 0.0f) && near_f(k3->border_box.h, 80.0f));
        CHECK(k4 && near_f(k4->border_box.x, 220.0f) && near_f(k4->border_box.y, 80.0f));

        // Flowing paragraph text splits into both column 0 (x < 150) and column 1 (x >= 170)
        const LayoutBox* txtcol = box_of("txtcol");
        CHECK(txtcol != nullptr);
        if (txtcol) {
            bool has_col0 = false, has_col1 = false;
            for (const auto& part : txtcol->children) {
                for (const auto& r : part->inline_runs) {
                    if (r.rect.x < 150.0f) has_col0 = true;
                    if (r.rect.x >= 165.0f) has_col1 = true;
                }
            }
            CHECK(has_col0 && has_col1);
        }
        const_cast<Document*>(b.document())->on_node_destroyed = nullptr;
    }
}

void test_mix_blend_modes_and_isolation() {
    // Verify exact W3C Compositing L1 separable & non-separable blend modes and isolation: isolate
    const char* html = R"HTML(
        <style>
            .bg { position: absolute; width: 40px; height: 40px; background: rgb(200, 100, 50); }
            .fg { width: 40px; height: 40px; background: rgb(50, 150, 200); }
            .fg2 { width: 40px; height: 40px; background: rgb(50, 200, 100); }
        </style>
        <div class="bg" style="left:0;top:0"><div class="fg" style="mix-blend-mode:multiply"></div></div>
        <div class="bg" style="left:50px;top:0"><div class="fg" style="mix-blend-mode:screen"></div></div>
        <div class="bg" style="left:100px;top:0"><div class="fg" style="mix-blend-mode:overlay"></div></div>
        <div class="bg" style="left:150px;top:0"><div class="fg" style="mix-blend-mode:darken"></div></div>
        <div class="bg" style="left:200px;top:0"><div class="fg" style="mix-blend-mode:lighten"></div></div>
        <div class="bg" style="left:250px;top:0"><div class="fg" style="mix-blend-mode:difference"></div></div>
        <div class="bg" style="left:300px;top:0"><div class="fg" style="mix-blend-mode:exclusion"></div></div>
        <div class="bg" style="left:350px;top:0"><div class="fg" style="mix-blend-mode:color-dodge"></div></div>
        <div class="bg" style="left:400px;top:0"><div class="fg" style="mix-blend-mode:color-burn"></div></div>
        <div class="bg" style="left:450px;top:0"><div class="fg" style="mix-blend-mode:hard-light"></div></div>
        <div class="bg" style="left:500px;top:0"><div class="fg" style="mix-blend-mode:soft-light"></div></div>

        <div class="bg" style="left:0;top:60px"><div class="fg2" style="mix-blend-mode:hue"></div></div>
        <div class="bg" style="left:50px;top:60px"><div class="fg2" style="mix-blend-mode:saturation"></div></div>
        <div class="bg" style="left:100px;top:60px"><div class="fg2" style="mix-blend-mode:color"></div></div>
        <div class="bg" style="left:150px;top:60px"><div class="fg2" style="mix-blend-mode:luminosity"></div></div>

        <div style="position:absolute;left:0;top:120px;width:40px;height:40px;background:#f00">
            <div style="isolation:isolate;width:40px;height:40px;background:#00f">
                <div style="mix-blend-mode:screen;width:40px;height:40px;background:#0f0"></div>
            </div>
        </div>
        <div style="position:absolute;left:50px;top:120px;width:40px;height:40px;background:#f00">
            <div style="isolation:isolate;width:40px;height:40px">
                <div style="mix-blend-mode:multiply;width:40px;height:40px;background:#0f0"></div>
            </div>
        </div>
        <div style="position:absolute;left:100px;top:120px;width:40px;height:40px;background:#f00">
            <div style="width:40px;height:40px">
                <div style="mix-blend-mode:multiply;width:40px;height:40px;background:#0f0"></div>
            </div>
        </div>
    )HTML";
    Page p(html, 560, 200);

    // Separable modes over bg=(200,100,50) with fg=(50,150,200)
    CHECK(p.is(20, 20, 39, 59, 39, 2));      // multiply
    CHECK(p.is(70, 20, 211, 191, 211, 2));   // screen
    CHECK(p.is(120, 20, 167, 118, 78, 2));   // overlay
    CHECK(p.is(170, 20, 50, 100, 50, 2));    // darken
    CHECK(p.is(220, 20, 200, 150, 200, 2));  // lighten
    CHECK(p.is(270, 20, 150, 50, 150, 2));   // difference
    CHECK(p.is(320, 20, 172, 132, 172, 2));  // exclusion
    CHECK(p.is(370, 20, 249, 243, 232, 2));  // color-dodge
    CHECK(p.is(420, 20, 0, 0, 0, 2));        // color-burn
    CHECK(p.is(470, 20, 78, 127, 167, 2));   // hard-light
    CHECK(p.is(520, 20, 174, 110, 86, 2));   // soft-light

    // Non-separable modes over bg=(200,100,50) with fg2=(50,200,100)
    // hue: SetLum(SetSat(fg2, sat(bg)), lum(bg)) -> (31, 181, 81)
    CHECK(p.is(20, 80, 31, 181, 81, 2));
    // saturation: SetLum(SetSat(bg, sat(fg2)), lum(bg)) -> bg & fg2 have equal sat (150/255) -> (200, 100, 50)
    CHECK(p.is(70, 80, 200, 100, 50, 2));
    // color: SetLum(fg2, lum(bg)) -> (31, 181, 81)
    CHECK(p.is(120, 80, 31, 181, 81, 2));
    // luminosity: SetLum(bg, lum(fg2)) -> (220, 120, 70)
    CHECK(p.is(170, 80, 220, 120, 70, 2));

    // isolation: isolate tests
    CHECK(p.is(20, 140, 0, 255, 255, 2));    // screen(#0f0, #00f) inside isolated box = cyan (no red bleed)
    CHECK(p.is(70, 140, 0, 255, 0, 2));      // multiply(#0f0, empty isolated group) = green (not black)
    CHECK(p.is(120, 140, 0, 0, 0, 2));       // multiply(#0f0, #f00) without isolation = black
}

// 32x32, one frame: blue in VP9, green in H.264 with BT.709 named in the stream
constexpr const char* kVp9Webm =
    "GkXfo59ChoEBQveBAULygQRC84EIQoKEd2VibUKHgQJChYECGFOAZwEAAAAAAAHGEU2bdLpNu4tTq4QVSalmU6yBoU27i1OrhBZUrmtTrIHG"
    "TbuMU6uEElTDZ1OsggEiTbuMU6uEHFO7a1OsggGw7AEAAAAAAABZAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"
    "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAVSalmoCrXsYMPQkBNgIRMYXZmV0GETGF2ZkSJiECPQAAA"
    "AAAAFlSua9euAQAAAAAAAE7XgQFzxYgAAAAAAAAAAZyBACK1nIN1bmSIgQCGhVZfVlA5g4EBI+ODhDuaygDgkLCBILqBIJqBAlWwhFW5gQFV"
    "7oEA7AEAAAAAAAACAAASVMNn1HNz0WPAi2PFiAAAAAAAAAABZ8icRaOHRU5DT0RFUkSHj0xhdmMgbGlidnB4LXZwOWfIoUWjiERVUkFUSU9O"
    "RIeTMDA6MDA6MDEuMDAwMDAwMDAwAB9DtnWw54EAo6uBAACAgkmDQgAB8AH2ADgkHBhKAAAwYAAAEN//+Ph3/////MkH///+REAAHFO7a5G7"
    "j7OBALeK94EB8YIBe/CBAw==";
constexpr const char* kH264Mp4 =
    "AAAAIGZ0eXBpc29tAAACAGlzb21pc28yYXZjMW1wNDEAAAL3bW9vdgAAAGxtdmhkAAAAAAAAAAAAAAAAAAAD6AAAA+gAAQAAAQAAAAAAAAAAAAAA"
    "AAEAAAAAAAAAAAAAAAAAAAABAAAAAAAAAAAAAAAAAABAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAgAAAkZ0cmFrAAAAXHRraGQAAAAD"
    "AAAAAAAAAAAAAAABAAAAAAAAA+gAAAAAAAAAAAAAAAAAAAAAAAEAAAAAAAAAAAAAAAAAAAABAAAAAAAAAAAAAAAAAABAAAAAACAAAAAgAAAAAAAk"
    "ZWR0cwAAABxlbHN0AAAAAAAAAAEAAAPoAAAAAAABAAAAAAG+bWRpYQAAACBtZGhkAAAAAAAAAAAAAAAAAABAAAAAQABVxAAAAAAALWhkbHIAAAAA"
    "AAAAAHZpZGUAAAAAAAAAAAAAAABWaWRlb0hhbmRsZXIAAAABaW1pbmYAAAAUdm1oZAAAAAEAAAAAAAAAAAAAACRkaW5mAAAAHGRyZWYAAAAAAAAA"
    "AQAAAAx1cmwgAAAAAQAAASlzdGJsAAAAxXN0c2QAAAAAAAAAAQAAALVhdmMxAAAAAAAAAAEAAAAAAAAAAAAAAAAAAAAAACAAIABIAAAASAAAAAAA"
    "AAABDExhdmMgbGlieDI2NAAAAAAAAAAAAAAAAAAAAAAAAAAAGP//AAAAO2F2Y0MBZAAK/+EAHWdkAAqscgRJbAWoCAgKAAADAAIAAAMABB4kSwjA"
    "AQAHaOhDgQyyLP34+AAAAAAQcGFzcAAAAAEAAAABAAAAFGJ0cnQAAAAAAAAA+AAAAAAAAAAYc3R0cwAAAAAAAAABAAAAAQAAQAAAAAAcc3RzYwAA"
    "AAAAAAABAAAAAQAAAAEAAAABAAAAFHN0c3oAAAAAAAAAHwAAAAEAAAAUc3RjbwAAAAAAAAABAAADJwAAAD11ZHRhAAAANW1ldGEAAAAAAAAAIWhk"
    "bHIAAAAAAAAAAG1kaXJhcHBsAAAAAAAAAAAAAAAACGlsc3QAAAAIZnJlZQAAACdtZGF0AAAAG2WIgQAFf/7ugr4FNDPd8IhRCx7+Fc+OT1xH/Q==";

// <image> in an SVG, alone and by way of a pattern as design programs write it
void test_svg_image() {
    // A PNG of 2x1 pixels: red, blue
    const std::string png = "data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAIAAAABCAIAAAB7QOjdAAAADUlEQVR4nGP4zwAE/wEHAAH/4iOeWQAAAABJRU5ErkJggg==";
    const std::string svg = "<svg style='display:block' width='40' height='20' viewBox='0 0 40 20'>";
    Page p(svg + "<image width='40' height='20' href='" + png + "'/></svg>" +
           svg + "<image width='20' height='20' preserveAspectRatio='xMaxYMid slice' xlink:href='" + png + "#part'/></svg>" +
           svg + "<rect width='40' height='20' fill='url(#pt)'/><defs><pattern id='pt' patternContentUnits='objectBoundingBox' width='1' height='1'>"
                 "<use xlink:href='#im' transform='scale(.5 1)'/></pattern><image id='im' width='2' height='1' xlink:href='" + png + "'/></defs></svg>", 100, 100);
    CHECK(p.is(3, 10, 255, 0, 0) && p.is(36, 10, 0, 0, 255));
    CHECK(p.is(18, 30, 0, 0, 255) && p.is(30, 30, 255, 255, 255));
    CHECK(p.is(3, 50, 255, 0, 0) && p.is(36, 50, 0, 0, 255));
}

// Wide pictures, many elements and many references: maps, charts, separators across the page
void test_svg_sizes() {
    const std::string wide = "viewBox='0 0 1600 200'><rect width='1600' height='200' fill='#f00'/><rect x='1500' y='150' width='100' height='50' fill='#00f'/></svg>";
    std::string many = "<svg style='display:block' width='300' height='100' viewBox='0 0 300 100'>", uses = many + "<path id='dot' d='M0 0h1v1h-1z'/>", refs = many;
    for (int i = 0; i < 30000; ++i) many += "<path d='M0 0h1v1z'/>";
    for (int i = 0; i < 30000; ++i) uses += "<use href='#dot'/>";
    for (int i = 0; i < 100; ++i) refs += "<rect width='1' height='1' fill='url(#g" + std::to_string(i) + ")'/>";
    const std::string last = "<rect x='200' width='100' height='100' fill='#0f0'/></svg>";
    std::string defs = "<svg style='position:absolute' width='0' height='0'>";
    for (int i = 0; i < 101; ++i) defs += "<linearGradient id='g" + std::to_string(i) + "'><stop stop-color='#f0f'/></linearGradient>";
    // The last ones lie far below, where the drawing is put off and needs a copy of the elements
    Page p(defs + "</svg><svg style='display:block' width='1600' height='200' " + wide + many + last + uses + "<use href='#dot' transform='translate(200) scale(100)' fill='#0f0'/></svg>" +
           "<div style='height:300px'></div>" + many + last + refs + "<rect x='200' width='100' height='100' fill='url(#g100)'/></svg>", 1600, 400);
    CHECK(p.is(800, 3, 255, 0, 0) && p.is(800, 197, 255, 0, 0) && p.is(1550, 170, 0, 0, 255) && p.is(1490, 170, 255, 0, 0) && p.is(1550, 140, 255, 0, 0));
    CHECK(p.is(250, 250, 0, 255, 0));
    CHECK(p.is(250, 350, 0, 255, 0));
    p.b.set_scroll_y(500.0f);
    p.b.render_software();
    CHECK(p.is(250, 250, 0, 255, 0) && p.is(250, 350, 255, 0, 255));

    Image img;
    CHECK(decode_svg("<svg xmlns='http://www.w3.org/2000/svg' width='1600' height='200' " + wide, 0, 0, Color::black(), img) && img.width == 1600 && img.height == 200);
    CHECK(decode_svg("<svg width='100' viewBox='0 0 24 48'></svg>", 0, 0, Color::black(), img) && img.width == 100 && img.height == 200);
    CHECK(decode_svg("<svg height='100' viewBox='0 0 24 48'></svg>", 0, 0, Color::black(), img) && img.width == 50 && img.height == 100);

    // Memory limits the pixels, not one side, and leaves the ratio as it is
    auto fit = [](float w, float h) { fit_svg_picture(w, h); return std::pair(static_cast<int>(w), static_cast<int>(h)); };
    CHECK(fit(3840.0f, 2160.0f) == std::pair(3840, 2160) && fit(0.2f, 10000.4f) == std::pair(1, 10000));
    const auto [w, h] = fit(40000.0f, 20000.0f);
    CHECK(static_cast<size_t>(w) * static_cast<size_t>(h) * 4 <= svg_picture_bytes() && std::abs(w - 2 * h) <= 2 && w > 2048);
    CHECK(fit(static_cast<float>(w), static_cast<float>(h)) == std::pair(w, h));
    set_active_device_tier(DeviceTier::WatchULV);
    const auto small = fit(4000.0f, 4000.0f);
    set_active_device_tier(DeviceTier::Desktop);
    CHECK(small == std::pair(1024, 1024));
}

// SVG files with and without a size, a ratio and a viewBox (CSS Images 3, 5). The values are those of Chromium.
void test_svg_natural_size() {
    struct Kind { const char* attrs; const char* sizes; const char* fits; };
    static constexpr const char* kFills = "90x70 40x70 90x30 90x70 90x70 90x70 90x70 90x70 90x70";
    const Kind kinds[] = {
        // natural | as it is, width 80, height 80, max-width 50, in an inline-block, in a flex container of 200
        {"", "300x150 | 300x150 80x150 300x80 50x150 300x150 300x150", kFills},
        {"width='60'", "60x150 | 60x150 80x150 60x80 50x150 60x150 60x150", "60x70 40x70 60x30 90x70 90x70 90x70 90x70 90x70 90x70"},
        {"height='60'", "300x60 | 300x60 80x60 300x80 50x60 300x60 300x60", "90x60 40x60 90x30 90x70 90x70 90x70 90x70 90x70 90x70"},
        {"width='60' height='40'", "60x40 | 60x40 80x53 120x80 50x33 60x40 60x40", "60x40 40x27 45x30 90x60 90x70 60x40 90x60 90x70 60x40"},
        {"width='100%' height='100%'", "300x150 | 300x150 80x150 300x80 50x150 300x150 300x150", kFills},
        {"width='2em' height='1em'", "32x16 | 32x16 80x40 160x80 32x16 32x16 32x16", nullptr},
        {"viewBox='0 0 100 50'", "300x150 | 400x200 80x40 160x80 50x25 0x0 200x100", "90x45 40x20 60x30 90x45 90x70 90x45 90x45 90x70 90x45"},
        {"viewBox='0 0 50 50'", "150x150 | 400x400 80x80 80x80 50x50 0x0 200x200", nullptr},
        {"viewBox='0 0 20 60'", "50x150 | 400x1200 80x240 27x80 50x150 0x0 200x600", nullptr},
        {"viewBox='0 0 100 50' width='60'", "60x30 | 60x30 80x40 160x80 50x25 60x30 60x30", "60x30 40x20 60x30 90x45 90x70 60x30 90x45 90x70 60x30"},
        {"viewBox='0 0 100 50' height='60'", "120x60 | 120x60 80x40 160x80 50x25 120x60 120x60", nullptr},
        {"viewBox='0 0 100 50' width='100%' height='100%'", "300x150 | 400x200 80x40 160x80 50x25 0x0 200x100", nullptr},
        {"viewBox='0 0 100 50' preserveAspectRatio='none'", "300x150 | 300x150 80x150 300x80 50x150 300x150 300x150", kFills},
        {"viewBox='0 0 0 50'", "300x150 | 300x150 80x150 300x80 50x150 300x150 300x150", nullptr},
    };
    // background-size auto, 40px auto, auto 30px, contain, cover; object-fit none, contain, cover, scale-down in 90x70
    const char* const fits[] = {"auto", "40px auto", "auto 30px", "contain", "cover", "none", "contain", "cover", "scale-down"};
    std::string rows = "<style>.r{width:400px}.r>*{vertical-align:top}</style>", cells = "<style>div{position:absolute;width:90px;height:70px}img{display:block;width:90px;height:70px;object-position:0 0}</style>";
    std::vector<const char*> fitted;
    for (const Kind& k : kinds) {
        const std::string url = "data:image/svg+xml,<svg xmlns='http://www.w3.org/2000/svg' " + std::string(k.attrs) + "><rect width='100%25' height='100%25' fill='red'/></svg>";
        const std::string img = "<img src=\"" + url + "\"";
        rows += "<div class=r>" + img + ">" + img + " style='width:80px'>" + img + " style='height:80px'>" + img + " style='max-width:50px'><span style='display:inline-block'>" + img + "></span><span style='display:flex;width:200px'>" + img + "></span></div>";
        if (!k.fits) continue;
        for (int i = 0; i < 9; ++i) {
            const std::string at = "left:" + std::to_string(i * 100) + "px;top:" + std::to_string(fitted.size() * 80) + "px";
            cells += i < 5 ? "<style>#b" + std::to_string(fitted.size()) + std::to_string(i) + "{background:url(\"" + url + "\") no-repeat 0 0/" + fits[i] + "}</style><div id=b" + std::to_string(fitted.size()) + std::to_string(i) + " style='" + at + "'></div>"
                           : "<div style='" + at + "'>" + img + " style='object-fit:" + fits[i] + "'></div>";
        }
        fitted.push_back(k.fits);
    }
    auto expect = [](const char* what, const std::string& got, const char* want) {
        if (got != want) std::fprintf(stderr, "  %s\n  got:  %s\n  want: %s\n", what, got.c_str(), want);
        return got == want;
    };
    Page p(rows, 1280, 744);
    for (size_t i = 0; i < std::size(kinds); ++i) {
        std::string got, err;
        p.b.js_engine().eval("[...document.querySelectorAll('.r')[" + std::to_string(i) + "].querySelectorAll('img')].map((i, n) => { const b = i.getBoundingClientRect(); return (n ? '' : i.naturalWidth + 'x' + i.naturalHeight + ' | ') + (b.width > 1 ? Math.round(b.width) + 'x' + Math.round(b.height) : '0x0'); }).join(' ')", &got, &err); // a line is at least 1 px wide
        CHECK(expect(kinds[i].attrs, got, kinds[i].sizes));
    }
    Page q(cells, 920, 640);
    for (size_t row = 0; row < fitted.size(); ++row) {
        std::string got;
        for (int i = 0; i < 9; ++i) {
            const int x = i * 100, y = static_cast<int>(row) * 80;
            int w = 0, h = 0;
            auto red = [&](int px, int py) { return q.at(px, py)[0] > 128 && q.at(px, py)[1] < 128; };
            for (int d = 0; d < 95; ++d) w += red(x + d, y + 2);
            for (int d = 0; d < 75; ++d) h += red(x + 2, y + d);
            got += (i ? " " : "") + std::to_string(w) + "x" + std::to_string(h);
        }
        CHECK(expect("fit", got, fitted[row]));
    }

    // Elements in the page, in Chromium: no width at all, and a limit for that from the height
    Page e("<style>svg{display:block}</style><svg width=0 height=10></svg><svg viewBox='0 0 100 50' height=60 style='max-width:50px'></svg><svg viewBox='0 0 100 50' height=60></svg>"
           "<svg viewBox='0 0 100 50' style='height:40px'></svg><svg width=60 style='max-width:50px'></svg>", 400, 300);
    std::string got;
    e.b.js_engine().eval("[...document.querySelectorAll('svg')].map(s => { const b = s.getBoundingClientRect(); return b.width + 'x' + b.height; }).join(' ')", &got);
    CHECK(expect("inline", got, "0x10 50x60 120x60 80x40 50x150"));

    // It is drawn for the size that is shown, not stretched
    const std::string line = "data:image/svg+xml,<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 300 150'><path d='M100 0h1v150h-1z'/></svg>";
    Page s("<img id=i src=\"" + line + "\" style='display:block;width:1200px'><canvas id=c width=1200 height=100 style='display:block'></canvas><script>const i = document.getElementById('i'), c = document.getElementById('c').getContext('2d');"
           "const draw = () => { c.drawImage(i, 0, 0, 1200, 600); c.drawImage(i, 100, 0, 10, 10, 800, 0, 40, 40); }; i.complete ? draw() : i.onload = draw;</script>", 1200, 720);
    s.b.update();
    s.b.render_software();
    for (const int y : {300, 680}) CHECK(s.is(398, y, 255, 255, 255) && s.is(401, y, 0, 0, 0) && s.is(403, y, 0, 0, 0) && s.is(405, y, 255, 255, 255));
    CHECK(s.is(801, 620, 0, 0, 0) && s.is(803, 620, 0, 0, 0) && s.is(806, 620, 255, 255, 255));
}

// References that multiply come to an end, always with the same picture, and what follows them is drawn
void test_svg_multiplied_references() {
    const std::pair<const char*, const char*> cases[] = {{"<rect width='1' height='1'/>", "#b7"}, {"<rect width='64' height='64'/>", "#b7"}, {"<path d='M0 0h64v64h-64z' fill='url(#p)'/>", "#b5"}};
    for (const auto& [leaf, top] : cases) {
        std::string svg = "<svg viewBox='0 0 64 64'><defs><pattern id='p' width='.5' height='.5'><rect width='9' height='9'/></pattern><g id='b0'>" + std::string(leaf) + "</g>";
        for (int level = 1; level < 9; ++level) {
            svg += "<g id='b" + std::to_string(level) + "'>";
            for (int i = 0; i < 10; ++i) svg += "<use href='#b" + std::to_string(level - 1) + "' x='" + std::to_string(i) + "'/>";
            svg += "</g>";
        }
        svg += "</defs><use href='" + std::string(top) + "'/><rect x='60' y='60' width='4' height='4' fill='#0f0'/></svg>";
        Image a, b;
        CHECK(decode_svg(svg, 64, 64, Color::black(), a) && decode_svg(svg, 64, 64, Color::black(), b) && a.rgba == b.rgba);
        const uint8_t* last = a.rgba.data() + (62 * 64 + 62) * 4;
        CHECK(last[0] == 0 && last[1] == 255 && last[3] == 255 && a.rgba[3] > 0);
    }
}

// However long a chain of references is, only a circle ends it
void test_svg_reference_chains() {
    auto chain = [](const std::string& first, const std::function<std::string(int)>& next, const std::string& last) {
        std::string svg = "<svg viewBox='0 0 64 64'><defs>" + first;
        for (int i = 1; i < 40; ++i) svg += next(i);
        Image img;
        CHECK(decode_svg(svg + "</defs>" + last + "</svg>", 64, 64, Color::black(), img));
        return img;
    };
    auto red = [](const Image& img, int x, int y) { const uint8_t* p = img.rgba.data() + (y * 64 + x) * 4; return p[0] == 255 && p[1] == 0 && p[2] == 0 && p[3] == 255; };
    auto empty = [](const Image& img, int x, int y) { return img.rgba[static_cast<size_t>(y * 64 + x) * 4 + 3] == 0; };
    const auto n = [](int i) { return std::to_string(i); };
    const Image use = chain("<rect id='u0' width='8' height='8' fill='#f00'/>", [&](int i) { return "<use id='u" + n(i) + "' href='#u" + n(i - 1) + "' x='1'/>"; }, "<use href='#u39'/>");
    CHECK(red(use, 40, 4) && empty(use, 37, 4));
    const Image clip = chain("<clipPath id='c0'><path d='M0 0h32v64h-32z'/></clipPath>", [&](int i) { return "<clipPath id='c" + n(i) + "'><path clip-path='url(#c" + n(i - 1) + ")' d='M0 0h64v64h-64z'/></clipPath>"; },
                             "<path clip-path='url(#c39)' fill='#f00' d='M0 0h64v64h-64z'/>");
    CHECK(red(clip, 10, 10) && empty(clip, 50, 10));
    const Image grad = chain("<linearGradient id='g0'><stop stop-color='#f00'/></linearGradient>", [&](int i) { return "<linearGradient id='g" + n(i) + "' href='#g" + n(i - 1) + "'/>"; },
                             "<path fill='url(#g39)' d='M0 0h64v64h-64z'/>");
    CHECK(red(grad, 10, 10));
    // What refers to an element around it is not drawn, the rest once
    const Image circle = chain("<g id='a'><path fill='#f00' fill-opacity='.5' d='M0 0h64v64h-64z'/><use href='#a'/><use href='#b'/></g><g id='b'><use href='#a'/></g>", [](int) { return std::string(); }, "<use href='#a'/>");
    CHECK(circle.rgba[3] >= 127 && circle.rgba[3] <= 128);
}

// The rules of the page and its variables reach the parts of an inline <svg>, also those <use> refers to
void test_svg_page_styles() {
    const std::string css = "<style>:root{--a:#f00}svg{display:block;width:40px;height:40px}.g{fill:#0f0}.s{fill:none;stroke:var(--a);stroke-width:20}"
                            ".in{--b:#00f}.v{fill:var(--b,#ff0)}.t{fill:url(#none) var(--a)}stop{stop-color:var(--a)}#hid{display:none}.spr{fill:var(--c,#0ff)}"
                            ".use{--c:#f0f}</style>";
    auto svg = [](const std::string& in, const char* attrs = "") { return "<svg viewBox='0 0 10 10' " + std::string(attrs) + ">" + in + "</svg>"; };
    const std::string rect = "<rect width='10' height='10' ";
    Page p(css + "<div id=hid><svg><symbol id=sym viewBox='0 0 10 10'>" + rect + "class=spr /></symbol></svg></div>" +
           svg(rect + "class=g />") + svg(rect + "class=s />") + svg("<g class=in>" + rect + "class=v /></g>") + svg(rect + "class=v />") +
           svg(rect + "fill='var(--a)'/>") + svg("<use href=#sym />") + svg("<use href=#sym />", "class=use") +
           svg("<linearGradient id=lg><stop offset=0 /><stop offset=1 /></linearGradient>" + rect + "fill='url(#lg)'/>") +
           svg(rect + "style='fill:var(--a)'/>", "style='opacity:.5'"), 200, 500);
    const uint8_t want[][3] = {{0, 255, 0}, {255, 0, 0}, {0, 0, 255}, {255, 255, 0}, {255, 0, 0}, {0, 255, 255}, {255, 0, 255}, {255, 0, 0}, {255, 128, 128}};
    int y = 20;
    for (const auto& c : want) {
        CHECK(p.is(20, y, c[0], c[1], c[2]));
        y += 40;
    }
}

// All layers of a background, each with its size, position, repetition and boxes (CSS Backgrounds 3)
void test_background_layers() {
    auto fill = [](const char* color) { return std::string("linear-gradient(") + color + "," + color + ")"; };
    const std::string svg = "url(\"data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='20' height='20'%3E%3Crect width='20' height='20' fill='blue'/%3E%3C/svg%3E\")";
    std::string css = "<style>div{position:absolute;width:100px;height:100px}</style>";
    int n = 0;
    auto box = [&](const std::string& style, const char* text = "") {
        css += "<div style='left:" + std::to_string(n++ * 120) + "px;top:0;" + style + "'>" + text + "</div>";
    };
    auto quoted = [&](std::string s) { // for the style attribute
        std::string out;
        for (char c : s) out += c == '\'' ? std::string("&#39;") : std::string(1, c);
        return out;
    };
    box(quoted("background:" + fill("red") + " 10px 10px/20px 20px no-repeat," + svg + " right 10px bottom 10px no-repeat," + fill("lime") + " 0 0/50px 100% no-repeat #ff0"));
    box("background:" + fill("red") + ";background-size:20px 20px;background-position:center;background-repeat:no-repeat;background-color:#0f0");
    box("box-sizing:border-box;border:20px solid transparent;padding:10px;background:" + fill("red") + " content-box, #00f padding-box");
    box("background:" + fill("red") + " 0 0/40px 40px space;background-color:#fff");
    box("font:100px/100px sans-serif;color:transparent;background:" + fill("red") + ";-webkit-background-clip:text", "\xE2\x96\x88");
    box("background:url(");
    box(quoted("background:#0f0;background:nonsense(1) red;background-image:" + svg + ";background-repeat:repeat-y"));
    Page p(css + "<div style='position:static;font:100px/100px sans-serif;margin-top:150px;width:900px'><span style='color:transparent;background:" + fill("red") +
           ";background-clip:text'>\xE2\x96\x88</span></div>", 1000, 400);
    CHECK(p.is(20, 20, 255, 0, 0) && p.is(5, 5, 0, 255, 0) && p.is(40, 60, 0, 255, 0) && p.is(60, 50, 255, 255, 0));
    CHECK(p.is(80, 80, 0, 0, 255) && p.is(95, 95, 255, 255, 0));
    CHECK(p.is(170, 50, 255, 0, 0) && p.is(150, 50, 0, 255, 0) && p.is(170, 65, 0, 255, 0));
    CHECK(p.is(245, 5, 255, 255, 255) && p.is(265, 50, 0, 0, 255) && p.is(290, 50, 255, 0, 0));
    CHECK(p.is(370, 10, 255, 0, 0) && p.is(410, 10, 255, 255, 255) && p.is(450, 90, 255, 0, 0));
    CHECK(p.is(505, 50, 255, 0, 0) && p.is(575, 50, 255, 255, 255)); // the glyph is not as wide as the box
    CHECK(p.is(730, 50, 0, 0, 255) && p.is(760, 50, 0, 255, 0));
    CHECK(p.is(25, 200, 255, 0, 0) && p.is(500, 200, 255, 255, 255));

    // That of the body is painted on the whole canvas
    Page canvas("<style>body{background:" + fill("#123456") + " 0 0/50px 50px !important;height:40px}</style>", 300, 300);
    CHECK(canvas.is(150, 20, 0x12, 0x34, 0x56) && canvas.is(290, 290, 0x12, 0x34, 0x56));
    // and so lies below boxes with a negative z-index, and counts once
    auto below = [](const char* color) {
        return std::string("<style>body{position:relative;height:100px;background:") + color + " !important}</style>"
               "<p style='position:absolute;z-index:-1;left:0;top:0;margin:0;width:50px;height:50px;background:#f00'></p>";
    };
    Page plain(below("#0f0"), 200, 200);
    CHECK(plain.is(20, 20, 255, 0, 0) && plain.is(100, 50, 0, 255, 0) && plain.is(100, 190, 0, 255, 0));
    Page half(below("rgba(0,0,255,.5)"), 200, 200);
    CHECK(half.is(20, 20, 255, 0, 0) && half.is(100, 50, 127, 127, 255) && half.is(100, 190, 127, 127, 255));
}

// Lines, sizes, stops and color spaces of gradients (CSS Images 4, 3)
void test_gradient_syntax() {
    struct Dot { int x, y; Color c; };
    const Color red = Color::rgb(255, 0, 0), blue = Color::rgb(0, 0, 255), green = Color::rgb(0, 255, 0);
    std::string many = "linear-gradient(90deg";
    for (int i = 0; i < 20; ++i) many += std::string(i % 2 ? ",blue " : ",red ") + std::to_string(i * 10) + "px " + std::to_string(i * 10 + 10) + "px";
    const std::vector<std::pair<std::string, std::vector<Dot>>> cases = {
        {"radial-gradient(red 50%,blue 50%)", {{160, 50, red}, {180, 50, blue}, {100, 80, red}, {100, 90, blue}}}, // through the corners
        {"radial-gradient(circle closest-side at 30px 40px,red 100%,blue 100%)", {{55, 40, red}, {65, 40, blue}, {30, 65, red}}},
        {"radial-gradient(circle,red 50%,blue 0)", {{150, 50, red}, {160, 50, blue}}},
        {"radial-gradient(farthest-side at 25% 50%,red 50%,blue 0)", {{120, 50, red}, {130, 50, blue}, {50, 70, red}, {50, 80, blue}}},
        {"radial-gradient(20px at right 40px bottom 50%,red 100%,blue 0)", {{145, 50, red}, {135, 50, blue}, {175, 50, red}}},
        {"radial-gradient(80px 20px at center,red 100%,blue 0)", {{30, 50, red}, {100, 65, red}, {100, 75, blue}}},
        {"radial-gradient(5em at 0 0,red 100%,blue 0)", {{45, 0, red}, {55, 0, blue}}},
        {"linear-gradient(to top right,red 50%,blue 50%)", {{120, 65, red}, {120, 55, blue}, {60, 35, red}, {60, 25, blue}}},
        {"linear-gradient(90deg,#000,25%,#fff)", {{50, 50, Color::rgb(128, 128, 128)}, {100, 50, Color::rgb(180, 180, 180)}}},
        {"linear-gradient(90deg in oklab,red,blue)", {{100, 50, Color::rgb(140, 83, 162)}}},
        {"linear-gradient(to right in hsl longer hue,red,blue)", {{100, 50, green}}},
        {"linear-gradient(90deg,oklch(62.8% .2577 29.23),blue)", {{100, 50, Color::rgb(140, 83, 162)}}}, // newer colors change the space
        {"linear-gradient(90deg,red calc(50% - 20px),blue 0)", {{75, 50, red}, {85, 50, blue}}},
        {"linear-gradient(in srgb 90deg,50px red,blue 0)", {{45, 50, red}, {55, 50, blue}}},
        {"-webkit-linear-gradient(left,red 50%,blue 50%)", {{50, 50, red}, {150, 50, blue}}},
        {"-webkit-radial-gradient(50px 50px,circle contain,red 100%,blue 0)", {{95, 50, red}, {105, 50, blue}}},
        {"conic-gradient(from 90deg at 25% 50%,red 25%,blue 0)", {{70, 70, red}, {70, 30, blue}, {30, 70, blue}}},
        {"conic-gradient(red 90deg,blue 0 .5turn,lime 0)", {{120, 30, red}, {120, 70, blue}, {80, 50, green}}},
        {many + ")", {{5, 50, red}, {15, 50, blue}, {185, 50, red}, {195, 50, blue}}},
        {"linear-gradient(red)", {{5, 5, red}, {195, 95, red}}},
        {"linear-gradient(to nowhere,red,blue)", {{5, 5, green}}},
        {"linear-gradient(red,10%)", {{5, 5, green}}},
        {"radial-gradient(circle 10px 20px,red,blue)", {{5, 5, green}}},
    };
    std::string html = "<style>div{position:absolute;width:200px;height:100px;font-size:10px;background:#0f0}</style>";
    for (size_t i = 0; i < cases.size(); ++i)
        html += "<div style='left:" + std::to_string(i % 4 * 210) + "px;top:" + std::to_string(i / 4 * 110) + "px;background:" + cases[i].first + "'></div>";
    Page p(html, 850, 700);
    for (size_t i = 0; i < cases.size(); ++i) {
        bool ok = true;
        for (const Dot& d : cases[i].second) ok &= p.is(static_cast<int>(i) % 4 * 210 + d.x, static_cast<int>(i) / 4 * 110 + d.y, d.c.r, d.c.g, d.c.b, 5);
        CHECK(ok);
        if (!ok) std::fprintf(stderr, "gradient: %s\n", cases[i].first.c_str());
    }
}

// A page has any number of pictures; only their pixels are bounded, and come back when they are needed
void test_many_images() {
    const DeviceTier before = active_memory_profile().tier;
    set_active_device_tier(DeviceTier::WatchULV);
    const size_t budget = active_memory_profile().image_cache_bytes;
    constexpr int kCount = 700, kLarge = 30, kSide = 512;
    auto color_of = [](int i) { return std::array<int, 3>{i * 53 % 256, i * 97 % 256, i / 3}; };
    std::string html = "<style>img{display:block;width:100px;height:20px}</style>";
    for (int i = 0; i < kCount; ++i) {
        const int side = i % (kCount / kLarge) == 0 ? kSide : 2;
        std::vector<uint8_t> px(static_cast<size_t>(side) * side * 4u, 255), png;
        for (size_t k = 0; k < px.size(); k += 4) for (size_t c = 0; c < 3; ++c) px[k + c] = static_cast<uint8_t>(color_of(i)[c]);
        CHECK(usr::encode_png_rgba(side, side, px.data(), png));
        html += "<img src='data:image/png;base64,";
        for (size_t k = 0; k < png.size(); k += 3) {
            const uint32_t v = static_cast<uint32_t>(png[k]) << 16 | (k + 1 < png.size() ? png[k + 1] : 0u) << 8 | (k + 2 < png.size() ? png[k + 2] : 0u);
            for (size_t d = 0; d < 4; ++d) html += d <= png.size() - k ? "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"[v >> (18 - 6 * d) & 63] : '=';
        }
        html += "'>";
    }
    {
        Page p(html, 200, 400);
        std::string got;
        CHECK(p.b.js_engine().eval("[...document.images].filter(i => i.complete && i.naturalWidth > 0).length", &got) && got == std::to_string(kCount));
        CHECK(Image::droppable_bytes.load() <= budget + size_t{kSide} * kSide * 4u);
        for (const int first : {kCount - 20, 0, kCount / 2, 0}) {
            p.b.set_scroll_y(static_cast<float>(first * 20));
            for (int i = 0; i < 3; ++i) { p.b.tick_frame(false, 0.016f); p.b.update(); }
            p.b.render_software();
            for (int i = 0; i < 20; ++i) {
                const auto c = color_of(first + i);
                CHECK(p.is(50, i * 20 + 10, c[0], c[1], c[2]));
            }
        }
        // Scripts read the pixels of pictures that are not in view
        CHECK(p.b.js_engine().eval("(() => { const c = document.createElement('canvas').getContext('2d'); return [0, 23, 322, 690].map(i => {"
                                   "c.drawImage(document.images[i], 0, 0, 10, 10); return [...c.getImageData(5, 5, 1, 1).data].slice(0, 3); }).join(' ') })()", &got));
        std::string want;
        for (const int i : {0, 23, 322, 690}) {
            const auto c = color_of(i);
            want += (i ? " " : "") + std::to_string(c[0]) + "," + std::to_string(c[1]) + "," + std::to_string(c[2]);
        }
        CHECK(got == want);
        CHECK(Image::droppable_bytes.load() <= budget + size_t{kSide} * kSide * 4u * 4u);
    }
    set_active_device_tier(before);
}

// Pictures keep their ratio and place in a box of another shape (CSS Images 3, 5.5)
void test_object_fit() {
    // 40x20: red on the left, blue on the right
    const std::string img = "<img src=\"data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='40' height='20'%3E%3Crect width='20' height='20' fill='red'/%3E"
                            "%3Crect x='20' width='20' height='20' fill='blue'/%3E%3C/svg%3E\" style='";
    const char* styles[] = {
        "object-fit:contain", "object-fit:contain;object-position:0 100%", "object-fit:cover;object-position:left", "object-fit:cover;object-position:right top",
        "object-fit:none;object-position:10px bottom", "object-fit:scale-down;object-position:right 5px top 5px", "object-fit:scale-down;width:20px;height:20px;margin-right:80px",
        "object-fit:none;object-position:-20px 0", "object-fit:contain;border-radius:40px", "object-fit:contain;object-fit:nonsense",
    };
    std::string html = "<style>body{font-size:0}img{width:80px;height:80px;background:#0f0;margin-right:20px}</style>";
    for (const char* s : styles) html += img + s + "'>";
    Page p(html, 1100, 100);
    const Color r = Color::rgb(255, 0, 0), b = Color::rgb(0, 0, 255), g = Color::rgb(0, 255, 0), w = Color::white();
    struct Dot { int i, x, y; Color c; };
    for (const Dot& d : {Dot{0, 10, 40, r}, {0, 70, 40, b}, {0, 40, 10, g}, {0, 40, 70, g}, {1, 10, 70, r}, {1, 10, 35, g}, {2, 10, 5, r}, {2, 75, 75, r}, {3, 5, 5, b}, {3, 75, 75, b},
                         {4, 15, 70, r}, {4, 45, 70, b}, {4, 5, 70, g}, {4, 55, 70, g}, {4, 15, 55, g}, {5, 40, 10, r}, {5, 70, 20, b}, {5, 78, 10, g}, {5, 40, 2, g},
                         {7, 5, 10, b}, {7, 25, 10, g}, {8, 5, 25, r}, {8, 3, 5, w}, {9, 10, 40, r}, {9, 40, 10, g}}) {
        const bool ok = p.is(d.i * 100 + d.x, d.y, d.c.r, d.c.g, d.c.b, 6);
        CHECK(ok);
        if (!ok) std::fprintf(stderr, "object: %s at %d %d\n", styles[d.i], d.x, d.y);
    }
}

// All shadows of a list, the first on top, and none of them inside the box (CSS Backgrounds 3, 6.1)
void test_box_shadows() {
    const char* styles[] = {
        "box-shadow:0 0 0 0 #fff0,0 0 0 1px transparent,0 0 #0000",
        "box-shadow:0 0 0 5px #f00,0 0 0 10px #00f",
        "background:rgba(255,0,0,.5);box-shadow:10px 10px 0 #000",
        "background:#ff0;box-shadow:inset 0 0 0 5px #0f0,inset 0 0 0 10px #00f,10px 0 #f0f",
        "color:#0a0;box-shadow:0 0 0 4px",
        "border-radius:50%;box-shadow:0 0 0 10px #00f",
        "background:#0f0;opacity:.5;box-shadow:0 0 0 10px #000",
        "box-shadow:0 0 30px 10px #000",
        "box-shadow:0 0 0 5px #f00;box-shadow:0 0 0 5px #00f,nonsense",
        "box-shadow:0 0 0 5px #f00;box-shadow:0 0 -1px #00f",
        "box-shadow:0 0 0 5px #f00;box-shadow:5px #00f",
    };
    std::string html = "<style>body{margin:0}div{position:absolute;width:60px;height:60px}</style>";
    int n = 0;
    for (const char* style : styles) {
        html += "<div id=d" + std::to_string(n) + " style='left:" + std::to_string(20 + n * 100) + "px;top:20px;" + style + "'></div>";
        ++n;
    }
    Page p(html, 1200, 120);
    auto at = [&](int i, int x, int y, int r, int g, int b, int tol = 1) { return p.is(20 + i * 100 + x, 20 + y, r, g, b, tol); };
    CHECK(at(0, 30, 30, 255, 255, 255) && at(0, -1, 30, 255, 255, 255));
    CHECK(at(1, -3, 30, 255, 0, 0) && at(1, -8, 30, 0, 0, 255) && at(1, 30, 30, 255, 255, 255) && at(1, 0, 0, 255, 255, 255));
    CHECK(at(2, 50, 50, 255, 127, 127) && at(2, 65, 65, 0, 0, 0));
    CHECK(at(3, 2, 30, 0, 255, 0) && at(3, 7, 30, 0, 0, 255) && at(3, 30, 30, 255, 255, 0) && at(3, 65, 30, 255, 0, 255));
    CHECK(at(4, -2, 30, 0, 170, 0));
    CHECK(at(5, -5, 30, 0, 0, 255) && at(5, 30, 30, 255, 255, 255) && at(5, 2, 2, 0, 0, 255));
    CHECK(at(6, 30, 30, 127, 255, 127) && at(6, -5, 30, 127, 127, 127));
    CHECK(at(7, 30, 30, 255, 255, 255) && at(7, 1, 1, 255, 255, 255) && !at(7, -5, 30, 255, 255, 255, 60));
    for (int i : {8, 9, 10}) CHECK(at(i, -3, 30, 255, 0, 0));
    std::string res, err;
    p.b.js_engine().eval("[1,3,7,0].map(i=>getComputedStyle(document.getElementById('d'+i)).boxShadow).join('|')+'|'+getComputedStyle(document.body).boxShadow", &res, &err);
    CHECK(res == "rgb(255, 0, 0) 0px 0px 0px 5px, rgb(0, 0, 255) 0px 0px 0px 10px|"
                 "rgb(0, 255, 0) 0px 0px 0px 5px inset, rgb(0, 0, 255) 0px 0px 0px 10px inset, rgb(255, 0, 255) 10px 0px 0px 0px|"
                 "rgb(0, 0, 0) 0px 0px 30px 10px|"
                 "rgba(255, 255, 255, 0) 0px 0px 0px 0px, rgba(0, 0, 0, 0) 0px 0px 0px 1px, rgba(0, 0, 0, 0) 0px 0px 0px 0px|none");
    if (!err.empty() || res.empty()) std::fprintf(stderr, "box shadows: %s %s\n", res.c_str(), err.c_str());
}

// Opposite insets do not stretch a picture (CSS 2.1 10.3.8)
void test_absolute_replaced() {
    Page p("<style>div{position:relative;width:200px;height:100px}img{position:absolute;left:0;top:0;right:0;bottom:0}</style>"
           "<div><img id=a style='left:-999px;top:-999px;right:-999px;bottom:-999px;margin:auto;min-width:100%;min-height:100%' src=\"data:image/svg+xml,"
           "%3Csvg xmlns='http://www.w3.org/2000/svg' width='300' height='150'/%3E\"></div>"
           "<div><img id=b style='height:50px' src=\"data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='30' height='15'/%3E\"></div>");
    std::string res, err;
    p.b.js_engine().eval("['a','b'].map(i=>{const r=document.getElementById(i).getBoundingClientRect();return [r.x,r.y,r.width,r.height].join()}).join('|')", &res, &err);
    CHECK(res == "-50,-25,300,150|0,100,100,50");
    if (res != "-50,-25,300,150|0,100,100,50") std::printf("  replaced: %s %s\n", res.c_str(), err.c_str());
}

// Every <img> tells the page when its picture is there, however it got its URL
void test_image_events() {
    auto svg = [](const char* color, int w) {
        return "data:image/svg+xml,%3Csvg%20xmlns='http://www.w3.org/2000/svg'%20width='" + std::to_string(w) + "'%20height='10'%3E%3Crect%20width='" +
               std::to_string(w) + "'%20height='10'%20fill='" + color + "'/%3E%3C/svg%3E";
    };
    Browser b(400, 300, true);
    b.load_html("<!DOCTYPE html><body style='margin:0'><script>const log=[];"
                "document.addEventListener('load',e=>{if(e.target.id=='cap')log.push('cap')},true);</script>"
                "<img id=a onload=\"log.push('a')\" onerror=\"log.push('bad a')\" src=\"" + svg("red", 20) + "\">"
                "<img id=cap src=\"" + svg("lime", 20) + "\"><img id=b><img id=c style='display:none'>"
                "<img id=bad onerror=\"log.push('bad')\" onload=\"log.push('good')\" src='data:image/png;base64,AAAA'>"
                "<img id=set sizes='(min-width: 300px) calc(50vw - 100px), 7px' srcset=\"" + svg("red", 50) + " 50w, " + svg("blue", 200) + " 200w, " +
                svg("green", 400) + " 400w\"><script>"
                "const on=i=>{const e=document.getElementById(i);e.addEventListener('load',()=>log.push(i));return e};"
                "on('b').setAttribute('src',\"" + svg("blue", 30) + "\");on('c').setAttribute('src',\"" + svg("teal", 30) + "\");"
                "const n=new Image;n.id='n';n.onload=()=>log.push('n');n.src=\"" + svg("pink", 30) + "\";document.body.appendChild(n);log.push('end');"
                "</script>", Url{});
    b.update();
    b.update();
    auto js = [&](const char* code) {
        std::string res, err;
        b.js_engine().eval(code, &res, &err);
        return err.empty() ? res : "error: " + err;
    };
    const std::string log = js("log[0] + '|' + log.slice(1).sort().join()");
    CHECK(log == "end|a,b,bad,c,cap,n");
    if (log != "end|a,b,bad,c,cap,n") std::printf("  image events: %s\n", log.c_str());
    // 100px wide by `sizes`: the picture of 200 pixels is enough up to a screen of 2x, and it has that size
    const std::string set = js("const s=document.getElementById('set');[s.naturalWidth,s.getBoundingClientRect().width,document.getElementById('a').naturalWidth].join()");
    CHECK(set == "100,100,20");
    if (set != "100,100,20") std::printf("  sizes: %s\n", set.c_str());
    js("document.getElementById('b').setAttribute('src',document.getElementById('a').src)");
    b.update();
    CHECK(js("log.filter(x=>x=='b').length") == "2");
    b.update();
    CHECK(js("log.length") == "8");
    CHECK(js("const l=new Image,e=l.loading;l.loading='LAZY';('loading' in HTMLImageElement.prototype)+e+l.loading+l.getAttribute('loading')") == "trueeagerlazyLAZY");
    const_cast<Document*>(b.document())->on_node_destroyed = nullptr;
}

// Only what decodes right is announced, and a <source> that cannot be played hands over to the next
void test_media_sources() {
    const std::string vp9 = std::string("data:video/webm;base64,") + kVp9Webm;
    std::string webm = vp9;
    webm[webm.find("VlA5g4") + 3] = '4'; // V_VP8
    const std::string mp4 = std::string("data:video/mp4;base64,") + kH264Mp4;
    const std::string poster = "data:image/svg+xml,%3Csvg xmlns='http://www.w3.org/2000/svg' width='32' height='32'%3E"
                               "%3Crect width='32' height='32' fill='red'/%3E%3C/svg%3E";
    const std::string video = "<video muted style=\"display:block;width:100px;height:100px\" ";
    Page p(video + ">" "<source src='" + webm + "' type='video/webm; codecs=vp8'><source src='" + mp4 + "' type='video/mp4'></video>" +
           video + "><source src='" + webm + "'><source src='" + mp4 + "'></video>" +
           video + "poster=\"" + poster + "\"><source src='" + webm + "'></video>" +
           video + "poster=\"" + poster + "\" src='" + webm + "'></video>" +
           video + "><source src='" + vp9 + "' type='video/webm; codecs=vp9'><source src='" + mp4 + "'></video>");
    CHECK(p.is(50, 50, 48, 192, 64, 6));
    CHECK(p.is(50, 150, 48, 192, 64, 6));
    CHECK(p.is(50, 250, 255, 0, 0));
    CHECK(p.is(50, 350, 255, 0, 0));
    CHECK(p.is(50, 450, 48, 63, 191, 3)); // as Chromium shows it

    const struct { const char* type; MediaSupport play; bool mse, record; } types[] = {
        {"video/mp4", MediaSupport::Maybe, true, true},
        {"video/mp4; codecs=\"avc1.64001F, mp4a.40.2\"", MediaSupport::Probably, true, true},
        {"video/mp4; codecs=avc1.42E01E", MediaSupport::Probably, true, true},
        {"video/mp4; codecs=\"avc1.6E001F\"", MediaSupport::No, false, false},
        {"video/mp4; codecs=\"av01.0.04M.08\"", MediaSupport::No, false, false},
        {"video/mp4; codecs=\"hvc1.1.6.L93.B0\"", MediaSupport::No, false, false},
        {"video/mp4; codecs=\"avc1.64001F, ec-3\"", MediaSupport::No, false, false},
        {"video/webm", MediaSupport::Maybe, true, true},
        {"video/webm; codecs=\"vp09.00.10.08\"", MediaSupport::Probably, true, false},
        {"video/webm;codecs=vp8,opus", MediaSupport::No, false, false},
        {"video/webm;codecs=h264,opus", MediaSupport::Probably, true, true},
        {"audio/webm; codecs=opus", MediaSupport::Probably, true, true},
        {"audio/webm; codecs=vorbis", MediaSupport::No, false, false},
        {"AUDIO/MPEG", MediaSupport::Maybe, true, false},
        {"audio/wav", MediaSupport::Probably, true, false},
        {"text/plain", MediaSupport::No, false, false},
    };
    for (const auto& t : types) {
        const bool ok = play_support(t.type) == t.play && mse_type_supported(t.type) == t.mse &&
                        recorder_type_supported(t.type) == t.record;
        if (!ok) std::fprintf(stderr, "  media type %s\n", t.type);
        CHECK(ok);
    }
    if (p.b.js_engine().available()) {
        std::string s;
        CHECK(p.b.js_engine().eval("const v = document.createElement('video'); [v.canPlayType('video/webm; codecs=vp9'),"
                                   " v.canPlayType('video/mp4'), v.canPlayType('video/mp4; codecs=avc1.64001f'),"
                                   " MediaSource.isTypeSupported('video/mp4; codecs=av01.0.04M.08'),"
                                   " MediaRecorder.isTypeSupported('video/webm;codecs=vp9'),"
                                   " MediaRecorder.isTypeSupported(new MediaRecorder(new MediaStream()).mimeType)].join()", &s) &&
              s == "probably,maybe,probably,false,false,true");
    }
}

// Changes of everything that an <svg> is drawn from, each after it was drawn
void test_svg_changes() {
    Page p("<style>svg { display: block } .dark .r { fill: blue } #v rect { fill: var(--c, lime) }</style><div id=box>"
           "<svg id=s width=100 height=20><rect id=r class=r width=50 height=20 fill=red /><rect x=50 width=50 height=20 style='fill: url(#g)'/></svg></div>"
           "<svg id=v width=100 height=20><rect width=100 height=20 /></svg>"
           "<svg id=d width=100 height=20><linearGradient id=g><stop id=stop stop-color=red /></linearGradient><g id=in></g></svg><p id=far></p>");
    if (!p.b.js_engine().available()) return;
    const auto after = [&p](const char* code) {
        p.b.js_engine().eval(code);
        p.b.tick_frame(false);
        p.b.render_software();
    };
    after("var S = s, R = r, B = box"); // the names end with the elements
    const auto left = [&](int r, int g, int b) { return p.is(25, 10, r, g, b); };
    const auto right = [&](int r, int g, int b) { return p.is(75, 10, r, g, b); };
    CHECK(left(255, 0, 0) && right(255, 0, 0) && p.is(50, 30, 0, 255, 0) && p.is(50, 50, 255, 255, 255));
    after("far.textContent = 'x'; far.style.height = '30px'");
    CHECK(left(255, 0, 0) && right(255, 0, 0));
    after("r.setAttribute('fill', 'lime')");
    CHECK(left(0, 255, 0) && right(255, 0, 0));
    after("box.className = 'dark'"); // a rule of the page, by an element outside
    CHECK(left(0, 0, 255));
    after("box.className = ''");
    CHECK(left(0, 255, 0));
    after("document.getElementById('stop').setAttribute('stop-color', 'blue')"); // in another <svg>
    CHECK(left(0, 255, 0) && right(0, 0, 255));
    after("box.style.setProperty('--c', 'red'); v.style.setProperty('--c', 'red')");
    CHECK(p.is(50, 30, 255, 0, 0));
    after("document.getElementById('in').innerHTML = '<rect width=100 height=20 fill=\"red\"/>'");
    CHECK(p.is(50, 50, 255, 0, 0));
    after("document.getElementById('in').firstChild.remove()");
    CHECK(p.is(50, 50, 255, 255, 255));
    after("S.remove(); R.setAttribute('fill', 'red'); B.append(S)"); // changed while it was away
    CHECK(left(255, 0, 0));
    after("B.remove(); S.firstChild.remove(); document.body.prepend(B)");
    CHECK(left(255, 255, 255) && right(0, 0, 255));
    after("g.id = 'other'; d.insertAdjacentHTML('beforeend', '<linearGradient id=g><stop stop-color=lime /></linearGradient>')");
    CHECK(right(0, 255, 0));
}

// Parts of an SVG without a size are as large as the viewport around; percentages are of it (SVG 2, 5.5, 8.2, 8.9)
void test_svg_viewports() {
    Page p(R"HTML(<style>svg { position: absolute }</style>
        <svg style="left:0;top:0;width:192px;height:48px"><symbol id=a viewBox="0 0 400 100"><rect width=400 height=100 fill=red /></symbol><use href="#a"/></svg>
        <svg style="left:0;top:100px;width:100px;height:50px" viewBox="0 0 200 100"><symbol id=b><svg viewBox="0 0 10 5"><rect width="100%" height="50%" fill="#00f"/></svg></symbol><use href="#b"/></svg>
        <svg style="left:0;top:200px;width:200px;height:50px" viewBox="0 0 10 10" preserveAspectRatio="xMinYMid"><rect width=10 height=10 fill="#0f0"/></svg>
        <svg style="left:300px;top:0;width:100px;height:100px" width=50 height=50><rect width=50 height=50 fill="#f0f"/><use href="#a" x="50%" y=50 width="25%"/></svg>
        <svg style="left:300px;top:200px;width:100px;height:50px" viewBox="0 0 10 10" preserveAspectRatio="xMidYMin slice"><rect width=10 height=5 fill="#0ff"/></svg>
        <svg style="left:500px;top:0;width:100px;height:100px" viewBox="0 0 100 100"><circle cx="50%" cy="50%" r="25%" fill="#f00"/><line x1=0 y1="90%" x2="100%" y2="90%" stroke="#00f" stroke-width=10 /></svg>)HTML");
    CHECK(p.is(5, 5, 255, 0, 0) && p.is(189, 44, 255, 0, 0) && p.is(195, 5, 255, 255, 255));
    CHECK(p.is(3, 103, 0, 0, 255) && p.is(97, 122, 0, 0, 255) && p.is(50, 130, 255, 255, 255));
    CHECK(p.is(3, 225, 0, 255, 0) && p.is(47, 225, 0, 255, 0) && p.is(100, 225, 255, 255, 255));
    CHECK(p.is(345, 45, 255, 0, 255) && p.is(355, 45, 255, 255, 255)); // not stretched to the box
    CHECK(p.is(345, 98, 255, 255, 255) && p.is(352, 98, 255, 0, 0) && p.is(372, 98, 255, 0, 0) && p.is(378, 98, 255, 255, 255)); // 25 wide, and 100 high: in the middle
    CHECK(p.is(302, 202, 0, 255, 255) && p.is(397, 247, 0, 255, 255));
    CHECK(p.is(527, 50, 255, 0, 0) && p.is(573, 50, 255, 0, 0) && p.is(522, 50, 255, 255, 255) && p.is(597, 90, 0, 0, 255));
}

// A nested <svg> and a <symbol> cut off what reaches over them, but not with overflow: visible (SVG 2, 3.5)
void test_svg_viewport_clip() {
    const std::string bar = "<rect x='-20' y='10' width='80' height='20' fill='#f00'/>", port = "x='30' y='30' width='40' height='40'";
    const std::string cells[] = {
        "<svg x='20' y='20' width='40' height='40'><circle cx='40' cy='20' r='20' fill='#f00'/></svg>",
        "<svg x='20' y='20' width='40' height='40' overflow='visible'><circle cx='40' cy='20' r='20' fill='#f00'/></svg>",
        "<svg class='v' x='20' y='20' width='40' height='40'><circle cx='40' cy='20' r='20' fill='#f00'/></svg>",
        "<symbol id='s' viewBox='0 0 10 10'><rect x='-5' y='2' width='20' height='6' fill='#f00'/></symbol><use href='#s' " + port + "/>",
        "<symbol id='t' viewBox='0 0 10 10' style='overflow:visible'><rect x='-5' y='2' width='20' height='6' fill='#f00'/></symbol><use href='#t' " + port + "/>",
        "<symbol id='u' viewBox='0 0 20 10' preserveAspectRatio='xMidYMid slice'><rect width='20' height='10' fill='#f00'/></symbol><use href='#u' " + port + "/>",
        "<svg " + port + " viewBox='0 0 20 10'><rect y='-20' width='20' height='50' fill='#f00'/></svg>",
        "<g transform='rotate(45 50 50)'><svg " + port + ">" + bar + "</svg></g>",
        "<svg " + port + " overflow='scroll'>" + bar + "</svg>",
        "<svg id='n' " + port + " opacity='.5'><rect x='-20' y='10' width='80' height='20' fill='#f00' stroke='#00f' stroke-width='8'/></svg>",
        "<use href='#n' x='10'/><svg width='0' height='40'><rect width='40' height='40' fill='#f00'/></svg>",
    };
    std::string html = "<style>.v{overflow:visible}</style>";
    for (size_t i = 0; i < std::size(cells); ++i) html += "<svg style='position:absolute;top:0;left:" + std::to_string(i * 100) + "px' width='100' height='100'>" + cells[i] + "</svg>";
    Page p(html, 1100, 100);
    struct Dot { int x, y; Color c; };
    const Color r = Color::rgb(255, 0, 0), w = Color::white(), pr = Color::rgb(255, 128, 128), pb = Color::rgb(128, 128, 255);
    for (const Dot& d : {Dot{57, 40, r}, {63, 40, w}, {157, 40, r}, {175, 40, r}, {275, 40, r}, {326, 50, w}, {333, 50, r}, {367, 50, r}, {374, 50, w}, {413, 50, r}, {487, 50, r},
                         {533, 33, r}, {567, 67, r}, {526, 50, w}, {574, 50, w}, {633, 33, r}, {650, 26, w}, {650, 74, w}, {750, 50, r}, {740, 40, r}, {728, 28, w}, {772, 72, w},
                         {833, 50, r}, {827, 50, w}, {874, 50, w}, {933, 50, pr}, {933, 40, pb}, {926, 50, w}, {974, 50, w}, {1043, 50, pr}, {1076, 50, pr}, {1036, 50, w}, {1084, 50, w}, {1010, 10, w}}) {
        const bool ok = p.is(d.x, d.y, d.c.r, d.c.g, d.c.b, 6);
        CHECK(ok);
        if (!ok) std::fprintf(stderr, "viewport: %s\n", cells[d.x / 100].c_str());
    }
}

// A <mask> of the page on boxes and on shapes: units, mask-type, mask-mode, lists, and references to nothing.
// The letters are what Chromium shows there, ? is an edge (or text, or a list on a shape).
void test_mask_elements() {
    const std::string defs = R"HTML(<svg width=0 height=0 style="position:absolute"><defs>
<mask id=m1><circle cx=40 cy=30 r=25 fill=white /></mask>
<mask id=m2 maskContentUnits=objectBoundingBox><rect x=.25 y=.25 width=.5 height=.5 fill=white /></mask>
<mask id=m3 maskUnits=userSpaceOnUse x=10 y=10 width=30 height=30><rect width=200 height=200 fill=white /></mask>
<mask id=m4><rect width=200 height=200 fill="#f00"/></mask>
<mask id=m5 mask-type=alpha><rect width=200 height=200 fill="#f00" fill-opacity=.5 /></mask>
<mask id=m6 style="mask-type:alpha"><rect width=40 height=200 fill=black /></mask>
<mask id=m7><linearGradient id=g><stop stop-color=white /><stop offset=1 stop-color=black /></linearGradient><rect width=80 height=60 fill="url(#g)"/></mask>
<mask id=m8 x=0 y=0 width=.5 height=1><rect width=200 height=200 fill=white /></mask>
<mask id=m9><text x=5 y=45 font-size=50 font-weight=bold fill=white>AB</text></mask>
<mask id=m10><rect width="50%" height=200 fill=white /></mask>
<mask id=m11 mask="url(#m8)"><rect width=200 height=200 fill=white /></mask>
<clipPath id=c1><circle cx=40 cy=30 r=25 /></clipPath>
</defs></svg>)HTML";
    const char* const styles[] = {
        "mask:url(#m1)",
        "mask:url(#m2)",
        "mask:url(#m3)",
        "mask:url(#m4)",
        "mask:url(#m5)",
        "mask:url(#m6)",
        "mask:url(#m7)",
        "mask:url(#m8)",
        "mask:url(#m9)",
        "mask:url(#m10)",
        "mask:url(#m11)",
        "mask:url(#none)",
        "mask:url(#c1)",
        "mask-image:url(#m4);mask-mode:alpha",
        "mask-image:url(#m6);mask-mode:luminance",
        "mask:url(#m1) 20px 10px/20px 20px",
        "-webkit-mask-image:url(#m1)",
        "mask:url(#m1),linear-gradient(90deg,#000 50%,#0000 0)",
        "mask:url(#m8) exclude,linear-gradient(#000,#000)",
        "mask:url(#m1) content-box;padding:10px;box-sizing:border-box",
        "mask:url(#m3);border:5px solid blue;box-sizing:border-box",
        "mask:url(#m2);transform:scale(.5)",};
    static constexpr std::string_view kBoxes[] = {
        "................................................................................?""??""??""??""??""??...................",
        "...?""??""?........................AAAAAAAA..BBBBBBBB..rrrr......?""??""??""??""?..rrrr.....?""??""??""??""??""??..........rrrrrrrr.",
        "..?""?rr?""?.....?""??""?.....rrr......AAAAAAAA..BBBBBBBB..rrrr......?""??""??""??""?..rrrr.....?""??""??""??""??""??..........rrrrrrrr.",
        "..?rrrr?.....rrrr.....rrr......AAAAAAAA..BBBBBBBB..rrrr......?""??""??""??""?..rrrr.....?""??""??""??""??""??..........rrrrrrrr.",
        "..?rrrr?.....rrrr.....rrr......AAAAAAAA..BBBBBBBB..rrrr......?""??""??""??""?..rrrr.....?""??""??""??""??""??..........rrrrrrrr.",
        "..?""?rr?......?""??""?..............AAAAAACC?.BBBBBBDD?.rrrr......?""??""??""??""?..rrrr.....?""??""??""??""??""??..........rrrrrrgg?",
        "...?""??.........................AAAAAACC?.BBBBBBDD?.rrrr......?""??""??""??""?..rrrr.....?""??""??""??""??""??..........rrrrrrgg?",
        ".....................................?""??.......?""??..............................?""??""??""??""??""??................?""??",
        "................................................................................?""??""??""??""??""??...................",
        "..............................................................................................................",
        "..............................................................................................................",
        ".....................rrrrrrrr..............?""??""?......?""??""?....rrrr?""?........rrrr....?""??""?.......................",
        ".....................rrrrrrrr.............?""?rr?""?....?""?rr?""?...rrrrr?""?.......rrrr...?""?rr?""?....rrr...............",
        ".....................rrrrrrrr.............?rrrr?....?rrrr?...rrrrrr?.......rrrr...?rrrr?....rrr.........?""?....",
        ".....................rrrrrrrr.............?rrrr?....?rrrr?...rrrrrr?.......rrrr...?rrrr?....rrr.........?""?....",
        ".....................rrrrrrgg?............?""?rr?.....?""?rr?....rrrrr?........rrgg...?""?rr?.......................",
        ".....................rrrrrrgg?.............?""??.......?""??.....rrrr?.........rrgg....?""??........................",
        "...........................?""??................................................................................",};
    static constexpr std::string_view kShapes[] = {
        "................................................................................?""??""??""??""??""??...................",
        ".?""?rr?""?..............rrr.......AAAAAAAA..BBBBBBBB..rrr.......?""??""??""??...rrrr.....?""??""??""??""??""??..........rrrrrrrr.",
        ".?rrrr?......?""??""?....rrr.......AAAAAAAA..BBBBBBBB..rrr.......?""??""??""??...rrrr.....?""??""??""??""??""??..........rrrrrrrr.",
        ".?rrrr?......rrrr....rrr.......AAAAAAAA..BBBBBBBB..rrr.......?""??""??""??...rrrr.....?""??""??""??""??""??..........rrrrrrrr.",
        ".?""?rr?.......rrrr..............AAAAAAAA..BBBBBBBB..rrr.......?""??""??""??...rrrr.....?""??""??""??""??""??..........rrrrrrrr.",
        "..?""??........?""??""?..............AAAAAAAA..BBBBBBBB..rrr.......?""??""??""??...rrrr.....?""??""??""??""??""??..........rrrrrrrr.",
        "...............................AAAAAAAA..BBBBBBBB..rrr.................rrrr.....?""??""??""??""??""??..........rrrrrrrr.",
        "................................................................................?""??""??""??""??""??...................",
        "................................................................................?""??""??""??""??""??...................",
        "..............................................................................................................",
        "............................................................?""??""??""??""??""??""??""??""??""??""?..............................",
        ".rrrrrrrr..rrrrrrrr..rrrrrrrr............?""?rr?""?....?""?rr?""?...?""??""??""??""??""??""??""??""??""??""?.?""?rr?""?....rrr.......?""??......",
        ".rrrrrrrr..rrrrrrrr..rrrrrrrr............?rrrr?....?rrrr?...?""??""??""??""??""??""??""??""??""??""?.?rrrr?....rrr.......?""??......",
        ".rrrrrrrr..rrrrrrrr..rrrrrrrr............?rrrr?....?rrrr?...?""??""??""??""??""??""??""??""??""??""?.?rrrr?....rrr................",
        ".rrrrrrrr..rrrrrrrr..rrrrrrrr............?""?rr?.....?""?rr?....?""??""??""??""??""??""??""??""??""??""?.?""?rr?........................",
        ".rrrrrrrr..rrrrrrrr..rrrrrrrr.............?""??.......?""??.....?""??""??""??""??""??""??""??""??""??""?..?""??.........................",
        ".rrrrrrrr..rrrrrrrr..rrrrrrrr...............................?""??""??""??""??""??""??""??""??""??""?..............................",
        "............................................................?""??""??""??""??""??""??""??""??""??""?..............................",};
    const std::pair<char, Color> colors[] = {{'.', Color::white()}, {'r', Color::rgb(255, 0, 0)}, {'g', Color::rgb(0, 170, 0)}, {'A', Color::rgb(255, 201, 201)},
                                             {'B', Color::rgb(255, 127, 127)}, {'C', Color::rgb(201, 237, 201)}, {'D', Color::rgb(127, 212, 127)}};
    for (const bool shapes : {false, true}) {
        std::string html = "<style>.c{position:absolute;width:80px;height:60px;background:red}.c div{position:absolute;left:60px;top:40px;width:30px;height:30px;background:#0a0}</style>" + defs;
        for (int i = 0; i < static_cast<int>(std::size(styles)); ++i) {
            const int at = shapes ? 0 : 10;
            const std::string pos = "left:" + std::to_string(i % 11 * 100 + at) + "px;top:" + std::to_string(i / 11 * 100 + at) + "px;";
            html += shapes ? "<svg style='position:absolute;" + pos + "' width=100 height=100><rect x=10 y=10 width=80 height=60 fill=red style='" + styles[i] + "'/></svg>"
                           : "<div class=c style='" + pos + styles[i] + "'><div></div></div>";
        }
        Page p(html, 1100, 200);
        for (int y = 0; y < 18; ++y)
            for (int x = 0; x < 110; ++x) {
                if (shapes && y / 10 * 11 + x / 10 == 9) continue; // not yet: percentages of the <svg> around a mask elsewhere
                const char want = (shapes ? kShapes : kBoxes)[y][static_cast<size_t>(x)];
                if (want == '?') continue;
                const Color c = std::find_if(std::begin(colors), std::end(colors), [&](const auto& k) { return k.first == want; })->second;
                const bool ok = p.is(x * 10 + 5, y * 10 + 5, c.r, c.g, c.b, 4);
                CHECK(ok);
                if (!ok) std::fprintf(stderr, "  %s: %s\n", shapes ? "shape" : "box", styles[y / 10 * 11 + x / 10]);
            }
    }
    // Later changes of the mask and of the style
    Page p("<svg width=0 height=0 style='position:absolute'><mask id=m><rect id=r width=20 height=50 fill=white /></mask></svg><style>.on{mask:url(#m)}</style>"
           "<div id=d style='width:50px;height:50px;background:red'></div><i id=i></i>", 100, 100);
    CHECK(p.is(40, 25, 255, 0, 0));
    p.b.js_engine().eval("d.className = 'on'");
    p.b.update();
    p.b.render_software();
    CHECK(p.is(10, 25, 255, 0, 0) && p.is(40, 25, 255, 255, 255));
    p.b.js_engine().eval("r.setAttribute('width', 45)");
    p.b.update();
    p.b.render_software();
    CHECK(p.is(40, 25, 255, 0, 0) && p.is(47, 25, 255, 255, 255));
}

// CSS transforms of elements in an <svg> win over the attribute; the origin is that of the picture or of the box.
// The letters are what Chromium shows, * is an edge.
void test_svg_css_transforms() {
    Page p(R"HTML(<style>svg{position:absolute;top:0}.r{transform:rotate(45deg);transform-origin:center;transform-box:fill-box}.o{transform-origin:50px 50px;transform:rotate(45deg)}.t{translate:20px 10px}.s{scale:.5}.rr{rotate:45deg}</style>
<svg style="left:0px" width=100 height=100><rect x=20 y=20 width=40 height=40 fill=red style="transform:scale(.5)"/></svg>
<svg style="left:100px" width=100 height=100><rect x=20 y=20 width=40 height=40 fill=red class=r /></svg>
<svg style="left:200px" width=100 height=100><rect x=20 y=20 width=40 height=40 fill=red class=o /></svg>
<svg style="left:300px" width=100 height=100><g class=t><rect x=20 y=20 width=40 height=40 fill=red /></g></svg>
<svg style="left:400px" width=100 height=100><rect x=20 y=20 width=40 height=40 fill=red class=s /></svg>
<svg style="left:500px" width=100 height=100><rect x=20 y=20 width=40 height=40 fill=red class=rr /></svg>
<svg style="left:600px" width=100 height=100><rect x=20 y=20 width=40 height=40 fill=red transform="translate(30)" style="transform:none"/></svg>
<svg style="left:700px" width=100 height=100><rect x=20 y=20 width=40 height=40 fill=red transform="translate(30)" transform-origin="50 50" /></svg>
<svg style="left:800px" width=100 height=100 viewBox="0 0 200 200"><rect x=20 y=20 width=40 height=40 fill=red style="transform:translate(50%,10px) rotate(10deg);transform-origin:50% 50%"/></svg>
<svg style="left:900px" width=100 height=100><rect x=20 y=20 width=40 height=40 fill=red transform="rotate(45)" transform-origin="40 40"/></svg>
<svg style="left:1000px" width=100 height=100><g style="transform:translate(10px,10px);opacity:.5"><rect x=20 y=20 width=40 height=40 fill=red style="transform-origin:0 0;transform:matrix(1,0,.5,1,0,0)"/></g></svg>)HTML", 1100, 100);
    static constexpr std::string_view kShown[] = {
        "..............................................................................................................",
        ".rr..........**.........**...............rr...........................................*r*....**...............",
        ".rr.........*rr*.......*rr*..............rr...................rrrr.........rrrr.......*r*...*rr*..............",
        "...........*rrrr*.....*rrrr*......rrrr............*...........rrrr.........rrrr............*rrrr*.......*****.",
        "...........*rrrr*......*rr*.......rrrr............r*..........rrrr.........rrrr............*rrrr*.......*****.",
        "............*rr*........**........rrrr............rr*.........rrrr.........rrrr.............*rr*.........*****",
        ".............**...................rrrr............r*.........................................**..........*****",
        "..................................................*...........................................................",
        "..............................................................................................................",
        "..............................................................................................................",
    };
    for (int y = 0; y < 10; ++y)
        for (int x = 0; x < 110; ++x)
            if (const char want = kShown[y][static_cast<size_t>(x)]; want != '*') {
                const int other = want == 'r' ? 0 : want == 'p' ? 128 : 255;
                CHECK(p.is(x * 10 + 5, y * 10 + 5, 255, other, other, 4));
            }
    // Another class is another picture
    p.b.js_engine().eval("document.querySelector('.s').setAttribute('class', 't')");
    p.b.update();
    p.b.render_software();
    CHECK(p.is(475, 65, 255, 0, 0) && p.is(425, 15, 255, 255, 255));
}

// <use> with parts of files (SVG 2, 5.5), in a shadow root and in a frame as well. Colours and events are those of Chromium.
void test_use_of_files() {
    const std::string type = "image/svg+xml", open = "<svg xmlns='http://www.w3.org/2000/svg' xmlns:xlink='http://www.w3.org/1999/xlink'>";
    const std::string second = open + "<symbol id='two' viewBox='0 0 10 10'><rect width='10' height='10' fill='#f80'/></symbol></svg>";
    const std::string sprite = open + R"SVG(<style>.k{fill:#0a0}</style>
<defs><linearGradient id="g"><stop offset=".5" stop-color="#00f"/><stop offset=".5" stop-color="#ff0"/></linearGradient><clipPath id="c"><rect width="5" height="10"/></clipPath></defs>
<symbol id="plain" viewBox="0 0 10 10"><rect width="10" height="10" fill="red"/><script>parent.ran = 1</script></symbol>
<symbol id="grad" viewBox="0 0 10 10"><rect width="10" height="10" fill="url(#g)"/></symbol>
<symbol id="styled" viewBox="0 0 10 10"><rect class="k" width="10" height="10"/></symbol>
<symbol id="cur" viewBox="0 0 10 10"><rect width="10" height="10" fill="currentColor"/></symbol>
<symbol id="var" viewBox="0 0 10 10"><rect width="10" height="10" style="fill:var(--c,red)"/></symbol>
<symbol id="same" viewBox="0 0 10 10"><use xlink:href="#inner"/></symbol><rect id="inner" width="10" height="10" fill="#f0f"/>
<symbol id="clip" viewBox="0 0 10 10"><rect width="10" height="10" fill="red" clip-path="url(#c)"/></symbol>
<symbol id="other" viewBox="0 0 10 10"><use href="second.svg#two"/></symbol>
<symbol id="loop" viewBox="0 0 10 10"><use href="loop.svg#l"/></symbol></svg>)SVG";
    const std::string loop = open + "<symbol id='l' viewBox='0 0 10 10'><rect width='10' height='10' fill='#08f'/><use href='icons.svg#loop'/></symbol></svg>";
    const FileServer other({{"/second.svg", {type + "\r\nAccess-Control-Allow-Origin: *", second}}});
    struct Case { std::string href; uint32_t left, right; char event; };
    const uint32_t none = 0xffffff;
    const std::vector<Case> cases = {
        {"icons.svg#plain", 0xff0000, 0xff0000, 'L'}, {"icons.svg#grad", 0x0000ff, 0xffff00, 'L'}, {"icons.svg#styled", 0x00aa00, 0x00aa00, 'L'},
        {"icons.svg#cur", 0x0044cc, 0x0044cc, 'L'}, {"icons.svg#var", 0x00cccc, 0x00cccc, 'L'}, {"icons.svg#same", 0xff00ff, 0xff00ff, 'L'},
        {"icons.svg#clip", 0xff0000, none, 'L'}, {"icons.svg#other", 0xff8800, 0xff8800, 'L'}, {"icons.svg#loop", 0x0088ff, 0x0088ff, 'L'},
        {"icons.svg#none", none, none, 'L'}, {"second.xml#two", 0xff8800, 0xff8800, 'L'}, {"second.txt#two", none, none, 'E'},
        {other.origin + "/second.svg#two", none, none, 'E'}, {"missing.svg#two", none, none, 'E'},
    };
    std::string body = "<!doctype html><style>body{margin:0}svg{position:absolute;color:#04c;--c:#0cc}.k{fill:red}</style>", want;
    for (size_t i = 0; i < cases.size(); ++i) {
        body += "<svg style='left:" + std::to_string(i * 50) + "px;top:0' width=40 height=40><use " + (i % 2 ? "xlink:" : "") + "href='" + cases[i].href + "' width=40 height=40 /></svg>";
        want += cases[i].event;
    }
    // The IDs of the page are others
    body += "<svg style='left:0;top:100px' width=40 height=40><g id=inner><rect width=40 height=40 /></g><symbol id=plain></symbol><linearGradient id=g></linearGradient></svg>"
            "<script>for (const u of document.querySelectorAll('use')) { u.onload = () => u.e = 'L'; u.onerror = () => u.e = 'E' }</script>";
    const FileServer own({{"/icons.svg", {type, sprite}}, {"/second.svg", {type, second}}, {"/loop.svg", {type, loop}}, {"/second.xml", {"text/xml", second}},
                          {"/second.txt", {"text/plain", second}}, {"/frame.html", {"text/html", body}}});
    for (const bool headless : {true, false}) {
        Browser b(800, 300, headless);
        auto is = [&](int x, int y, uint32_t rgb) {
            const auto& sw = b.software_renderer();
            const uint8_t* p = sw.pixels() + ((static_cast<size_t>(y) + static_cast<size_t>(b.chrome_height())) * sw.width() + static_cast<size_t>(x)) * 4u;
            auto near = [](int a, uint32_t c) { return std::abs(a - static_cast<int>(c & 255u)) <= 3; };
            return near(p[0], rgb >> 16) && near(p[1], rgb >> 8) && near(p[2], rgb);
        };
        auto run = [&](auto&& done) { // files come later in a window
            for (int i = 0; i < 500; ++i) {
                b.tick_frame(false, 0.016f);
                b.update();
                b.render_software();
                if (done()) return true;
                if (!headless) ::usleep(4000);
            }
            return false;
        };
        auto shown = [&] {
            for (size_t i = 0; i < cases.size(); ++i)
                if (const int x = static_cast<int>(i) * 50; !is(x + 10, 20, cases[i].left) || !is(x + 30, 20, cases[i].right)) return false;
            return true;
        };
        auto value = [&](const std::string& js) {
            std::string out, err;
            b.js_engine().eval(js, &out, &err);
            return out;
        };
        const Url at = Url::parse(own.origin + "/");
        b.load_html(body, at);
        CHECK(run([&] { return shown() && value("[...document.querySelectorAll('use')].map(u => u.e || '-').join('')") == want; }));
        for (size_t i = 0; i < cases.size(); ++i) {
            const int x = static_cast<int>(i) * 50;
            CHECK(is(x + 10, 20, cases[i].left) && is(x + 30, 20, cases[i].right));
        }
        CHECK(value("String(window.ran)") == "undefined");
        // Another reference, and none
        value("document.querySelector('use').setAttribute('href', 'second.svg#two')");
        CHECK(run([&] { return is(10, 20, 0xff8800); }));
        value("document.querySelector('use').removeAttribute('href')");
        CHECK(run([&] { return is(10, 20, none); }));
        b.load_html("<!doctype html><body style='margin:0'><iframe style='border:0;width:800px;height:100px;display:block' src=frame.html></iframe>", at);
        CHECK(run(shown));
        // The address of the page itself, also with another base and after a change of the reference
        const std::string here = own.origin + "/dir/page.html?a=1", svg = "<svg style='position:absolute;top:0;left:", use = "px' width=40 height=40><use width=40 height=40 href='";
        b.load_html("<!doctype html><base href='/else/'><body style='margin:0'><svg width=0 height=0><symbol id='a b' viewBox='0 0 1 1'><rect width=1 height=1 fill='#0a0'/></symbol>"
                    "<symbol id=s viewBox='0 0 1 1'><rect width=1 height=1 fill='#04c'/></symbol></svg>" + svg + "0" + use + here + "#s'/></svg>" + svg + "50" + use + "../dir/page.html?a=1#a%20b'/></svg>" +
                    svg + "100" + use + "page.html#s'/></svg>" + svg + "150" + use + here + "#none'/></svg>", Url::parse(here + "#top"));
        CHECK(run([&] { return is(20, 20, 0x0044cc) && is(70, 20, 0x00aa00) && is(120, 20, none) && is(170, 20, none); }));
        value("document.querySelectorAll('use')[0].setAttribute('href', '" + here + "#a b'); document.querySelectorAll('use')[1].setAttribute('href', '#s')");
        CHECK(run([&] { return is(20, 20, 0x00aa00) && is(70, 20, 0x0044cc); }));
        b.load_html("<!doctype html><body style='margin:0'><div id=h></div><script>h.attachShadow({mode: 'open'}).innerHTML = "
                    "'<svg style=\"display:block\" width=40 height=40><use href=\"icons.svg#styled\" width=40 height=40 /></svg>'</script>", at);
        CHECK(run([&] { return is(20, 20, 0x00aa00); }));
        b.load_html("<!doctype html><meta http-equiv=Content-Security-Policy content=\"img-src 'none'\"><body style='margin:0'>"
                    "<svg style='display:block' width=40 height=40><use id=u href='icons.svg#plain' width=40 height=40 onerror='this.e = 1'/></svg>", at);
        run([&] { return value("String(u.e)") == "1"; });
        CHECK(value("String(u.e)") == "1" && is(20, 20, none));
        if (b.document()) const_cast<Document*>(b.document())->on_node_destroyed = nullptr;
    }
}

} // namespace

// Bilinear rows agree with the plain formula for every weight, straight and premultiplied,
// opaque and translucent texels, inside the image and clamped at its edges.
void test_image_sampler_rows() {
    uint32_t seed = 12345u;
    auto next = [&] { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; return seed; };
    size_t wrong = 0, checked = 0;
    for (int round = 0; round < 400; ++round) {
        const int w = 1 + static_cast<int>(next() % 40), h = 1 + static_cast<int>(next() % 40);
        const bool premul = next() & 1;
        const unsigned opaque_share = next() % 4; // 0: all opaque ... 3: mostly translucent
        std::vector<uint8_t> img(static_cast<size_t>(w) * h * 4u);
        for (size_t i = 0; i < img.size(); i += 4) {
            uint32_t a = next() % 4 < opaque_share ? next() & 255u : 255u;
            for (int k = 0; k < 3; ++k) img[i + k] = static_cast<uint8_t>(next() & 255u);
            img[i + 3] = static_cast<uint8_t>(a);
            if (premul) for (int k = 0; k < 3; ++k) img[i + k] = static_cast<uint8_t>(img[i + k] * a / 255u);
        }
        ImageSampler sampler(img.data(), w, h, premul);
        auto texel = [&](int64_t x, int64_t y) {
            x = std::clamp<int64_t>(x, 0, w - 1);
            y = std::clamp<int64_t>(y, 0, h - 1);
            return img.data() + (static_cast<size_t>(y) * w + static_cast<size_t>(x)) * 4u;
        };
        const int n = 1 + static_cast<int>(next() % 64);
        // Fractions near 0 and 1 hit the weights 0 and 256.
        auto coord = [&](int size) {
            const double frac[] = {0.0, 0.5, 0.5 + 65407.0 / 65536.0, 0.5 + 65408.0 / 65536.0, (next() % 65536) / 65536.0};
            return static_cast<double>(static_cast<int>(next() % (size + 2)) - 1) + frac[next() % 5];
        };
        const double u = coord(w), v = coord(h);
        const double du = (static_cast<int>(next() % 4000) - 1000) / 1000.0, dv = (static_cast<int>(next() % 600) - 300) / 1000.0;
        std::vector<uint8_t> out(static_cast<size_t>(n) * 4u);
        sampler.row(u, v, du, dv, n, out.data());
        int64_t uf = std::llround((u - 0.5) * 65536.0), vf = std::llround((v - 0.5) * 65536.0);
        const int64_t duf = std::llround(du * 65536.0), dvf = std::llround(dv * 65536.0);
        if (duf == 65536 && dvf == 0 && ((uf | vf) & 0xFFFF) == 0) continue; // the copy path, below
        for (int i = 0; i < n; ++i, uf += duf, vf += dvf) {
            const int64_t ix = uf >> 16, iy = vf >> 16;
            const uint32_t wx1 = static_cast<uint32_t>((uf & 0xFFFF) + 128) >> 8, wx0 = 256u - wx1;
            const uint32_t wy1 = static_cast<uint32_t>((vf & 0xFFFF) + 128) >> 8, wy0 = 256u - wy1;
            const uint8_t *p00 = texel(ix, iy), *p10 = texel(ix + 1, iy), *p01 = texel(ix, iy + 1), *p11 = texel(ix + 1, iy + 1);
            const uint32_t w00 = wx0 * wy0, w10 = wx1 * wy0, w01 = wx0 * wy1, w11 = wx1 * wy1;
            uint8_t want[4];
            if (premul || (p00[3] & p10[3] & p01[3] & p11[3]) == 255u) {
                for (int k = 0; k < 4; ++k)
                    want[k] = static_cast<uint8_t>((p00[k] * w00 + p10[k] * w10 + p01[k] * w01 + p11[k] * w11 + 32768u) >> 16);
            } else {
                const uint64_t a00 = uint64_t{p00[3]} * w00, a10 = uint64_t{p10[3]} * w10;
                const uint64_t a01 = uint64_t{p01[3]} * w01, a11 = uint64_t{p11[3]} * w11;
                for (int k = 0; k < 3; ++k)
                    want[k] = static_cast<uint8_t>((p00[k] * a00 + p10[k] * a10 + p01[k] * a01 + p11[k] * a11 + 8355840u) / 16711680u);
                want[3] = static_cast<uint8_t>((a00 + a10 + a01 + a11 + 32768u) >> 16);
            }
            ++checked;
            if (std::memcmp(want, out.data() + i * 4, 4) != 0 && !wrong++)
                std::fprintf(stderr, "  sampler %dx%d premul %d at %d: got %d,%d,%d,%d want %d,%d,%d,%d\n", w, h, premul, i,
                             out[i * 4], out[i * 4 + 1], out[i * 4 + 2], out[i * 4 + 3], want[0], want[1], want[2], want[3]);
        }
    }
    CHECK(checked > 5000 && wrong == 0);
    // Whole texels one to one are copied, premultiplied if needed.
    for (int round = 0; round < 64; ++round) {
        const int w = 1 + static_cast<int>(next() % 50), y = static_cast<int>(next() % 3);
        const bool premul = round & 1;
        std::vector<uint8_t> img(static_cast<size_t>(w) * 3 * 4u);
        for (size_t i = 0; i < img.size(); ++i) img[i] = static_cast<uint8_t>(round & 2 && i % 4 == 3 ? 255u : next());
        if (premul) for (size_t i = 0; i < img.size(); i += 4) premultiply_px(&img[i], &img[i]);
        ImageSampler sampler(img.data(), w, 3, premul);
        const int x = static_cast<int>(next() % w), n = w - x;
        std::vector<uint8_t> out(static_cast<size_t>(n) * 4u), want(out.size());
        const uint8_t* src = img.data() + (static_cast<size_t>(y) * w + x) * 4u;
        uint32_t all = 255u;
        for (int i = 0; i < n; ++i) {
            if (premul) std::memcpy(&want[i * 4], src + i * 4, 4);
            else premultiply_px(src + i * 4, &want[i * 4]);
            all &= want[i * 4 + 3];
        }
        const bool opaque = sampler.row(x + 0.5, y + 0.5, 1.0, 0.0, n, out.data());
        CHECK(out == want && opaque == (all == 255u));
    }
    // The kernel itself, against its scalar reference, for all weights and random texels.
    wrong = 0;
    for (uint32_t wx1 = 0; wx1 <= 256; ++wx1) {
        for (uint32_t wy1 = 0; wy1 <= 256; wy1 += 1 + wx1 % 7) {
            uint8_t top[8], bottom[8], got[4], want[4];
            for (int k = 0; k < 8; ++k) {
                top[k] = static_cast<uint8_t>(wx1 & 1 ? 255u : next());
                bottom[k] = static_cast<uint8_t>(wy1 & 1 ? 255u : next());
            }
            bilerp(top, bottom, 256 - wx1, wx1, 256 - wy1, wy1, got);
            bilerp_scalar(top, bottom, 256 - wx1, wx1, 256 - wy1, wy1, want);
            wrong += std::memcmp(got, want, 4) != 0;
        }
    }
    CHECK(wrong == 0);
}

void run_gfx_tests() {
    with_gl([](Both& t) { // first, before anything starts threads
        t.gl.set_gpu_effects(true); // also where C++ is faster, as with OpenGL in software here
        test_gl_images(t);
        test_gl_gradients(t);
        test_gl_huge_blur(t);
        test_gl_layers(t);
        test_gl_perspective(t);
        test_gl_masks(t);
        test_gl_per_corner_radii(t);
        test_gl_elliptical_radii(t);
        test_gl_same_shapes(t);
        test_gl_backdrop(t);
        test_gl_smooth_clips(t);
        test_gl_drawn_layers(t);
        test_gl_changing_layers(t);
        test_gl_filtered_layers(t);
        test_gl_partial_upload(t);
    });
    test_gradient_page();
    test_transforms();
    test_rounded_clip();
    test_clip_path_shapes();
    test_clip_path_boxes();
    test_background_blend_and_attachment();
    test_per_corner_border_radius_css();
    test_per_corner_border_radius_pixels();
    test_elliptical_radius_pixels();
    test_border_image_pixels();
    test_css_svg_mask_icons();
    test_svg_viewports();
    test_svg_changes();
    test_svg_viewport_clip();
    test_mask_elements();
    test_use_of_files();
    test_svg_css_transforms();
    test_css_masks();
    test_flex_auto_min_size_carousel();
    test_transparent_iframe_canvas();
    test_golem_eula_gate_rendering();
    test_grid_named_lines();
    test_multicol_layout();
    test_mix_blend_modes_and_isolation();
    test_blur_batches();
    test_huge_blur();
    test_layers();
    test_huge_filters();
    test_band_independence();
    test_tiled_background();
    test_late_background();
    test_partial_raster();
    test_damage_size();
    test_half_pixels();
    test_blur_grid();
    test_shared_layers();
    test_blur_strength();
    test_backdrop_filters();
    test_backdrop_chain();
    test_backdrop_band_seam();
    test_svg_clip_from_style();
    test_svg_clip_box();
    test_svg_mask();
    test_svg_pattern();
    test_svg_marker();
    test_svg_filter_primitives();
    test_svg_filter_image();
    test_svg_filter();
    test_svg_filter_functions();
    test_filter_references();
    test_foreign_under_shapes();
    test_mask_boxes();
    test_foreign_effects();
    test_svg_mask_pictures();
    test_svg_hits();
    test_clip_path_references();
    test_svg_gradient_masks();
    test_svg_default_fill();
    test_svg_fill_change();
    test_canvas_size();
    test_media_sources();
    test_image_events();
    test_absolute_replaced();
    test_background_layers();
    test_gradient_syntax();
    test_object_fit();
    test_many_images();
    test_box_shadows();
    test_svg_page_styles();
    test_svg_image();
    test_svg_sizes();
    test_svg_natural_size();
    test_svg_multiplied_references();
    test_svg_reference_chains();
    test_image_sampler_rows();
    {
        Browser probe(64, 64, true);
        if (probe.js_engine().available()) {
            test_canvas_clip();
            test_canvas_stroke();
            test_canvas_composite();
            test_canvas_shadow();
            test_canvas_paint();
            test_canvas_text();
            test_canvas_text_properties();
            test_canvas_filter();
            test_canvas_paths();
            test_canvas_path_failure();
            test_put_image_data_bounds();
        }
    }
    std::printf("gfx tests: %d passed, %d failed, %d groups not tested\n", g_gfx_pass, g_gfx_fail, g_not_tested);
}
