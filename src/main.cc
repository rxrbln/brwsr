// brwsr CLI entrypoint and interactive event loop
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"
#include "gfx/gl_renderer.h"
#include "gfx/image.h"
#include "platform/platform.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

bool parse_size(const char* s, int& w, int& h) {
    const char* x = std::strchr(s, 'x');
    if (!x) x = std::strchr(s, 'X');
    if (!x) return false;
    w = std::atoi(s);
    h = std::atoi(x + 1);
    return w >= 64 && h >= 64 && w <= 8192 && h <= 8192;
}

} // namespace

int main(int argc, char** argv) {
    std::string url = "about:home";
    std::string dump_png, dump_ppm, dump_bmp;
    int width = 1280, height = 800;
    bool headless = false;
    bool force_sw = false;

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--headless") == 0) {
            headless = true;
        } else if (std::strcmp(argv[i], "--sw") == 0) {
            force_sw = true;
        } else if (std::strcmp(argv[i], "--dump-png") == 0 && i + 1 < argc) {
            dump_png = argv[++i];
            headless = true;
        } else if (std::strcmp(argv[i], "--dump-ppm") == 0 && i + 1 < argc) {
            dump_ppm = argv[++i];
            headless = true;
        } else if (std::strcmp(argv[i], "--dump-bmp") == 0 && i + 1 < argc) {
            dump_bmp = argv[++i];
            headless = true;
        } else if (std::strcmp(argv[i], "--size") == 0 && i + 1 < argc) {
            if (!parse_size(argv[++i], width, height)) {
                std::fprintf(stderr, "brwsr: invalid --size (expected WxH)\n");
                return 1;
            }
        } else if (std::strcmp(argv[i], "-h") == 0 || std::strcmp(argv[i], "--help") == 0) {
            std::printf("usage: brwsr [url] [--size WxH] [--sw] [--headless] [--dump-png FILE] [--dump-ppm FILE] [--dump-bmp FILE]\n");
            return 0;
        } else if (argv[i][0] != '-') {
            url = argv[i];
        }
    }

    if (headless) {
        brwsr::Browser browser(width, height, true);
        browser.navigate(url);
        browser.render_software();
        const auto& sw = browser.software_renderer();
        if (!dump_png.empty()) {
            if (!brwsr::write_png(dump_png, sw.width(), sw.height(), sw.pixels())) {
                std::fprintf(stderr, "brwsr: failed to write %s\n", dump_png.c_str());
                return 1;
            }
        }
        if (!dump_ppm.empty()) {
            if (!brwsr::write_ppm(dump_ppm, sw.width(), sw.height(), sw.pixels())) {
                std::fprintf(stderr, "brwsr: failed to write %s\n", dump_ppm.c_str());
                return 1;
            }
        }
        if (!dump_bmp.empty()) {
            if (!brwsr::write_bmp(dump_bmp, sw.width(), sw.height(), sw.pixels())) {
                std::fprintf(stderr, "brwsr: failed to write %s\n", dump_bmp.c_str());
                return 1;
            }
        }
        return 0;
    }

    brwsr::PlatformWindow win;
    if (!win.create("brwsr", width, height, !force_sw)) {
        std::fprintf(stderr, "brwsr: failed to create window (try --headless --dump-ppm out.ppm)\n");
        return 1;
    }

    brwsr::GlRenderer gl;
    const bool use_gl = !force_sw && win.has_gl() && gl.init();

    brwsr::Browser browser(win.width(), win.height(), false);
    browser.navigate(url);
    win.set_title(browser.window_title());

    std::vector<brwsr::InputEvent> events;
    bool running = true;
    while (running) {
        events.clear();
        win.poll_events(events);
        for (const auto& ev : events) {
            if (!browser.handle_event(ev)) {
                running = false;
                break;
            }
        }
        if (!running) break;

        win.set_title(browser.window_title());
        if (use_gl) {
            browser.render_gl(gl);
            win.swap_gl();
        } else {
            browser.render_software();
            const auto& sw = browser.software_renderer();
            win.present_rgba(sw.pixels(), sw.width(), sw.height());
        }
        win.sleep_ms(16);
    }

    gl.shutdown();
    win.destroy();
    return 0;
}
