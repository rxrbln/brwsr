// brwsr CLI entrypoint and interactive event loop
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"
#include "core/memory_profile.h"
#ifndef BRWSR_KRNL
#include "browser/async_host.h"
#include <chrono>
#else
#include "libc/time.h"
#endif
#include "gfx/gl_renderer.h"
#include "gfx/image.h"
#include "media/live_stream.h"
#include "platform/platform.h"
#include "platform/crash_report.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace {

// The window is full screen for a page, too; what the user had before comes back after it
class FullScreen {
public:
    void follow(brwsr::PlatformWindow& win, bool wanted) {
        if (wanted == _page) return;
        if (wanted) _before = win.is_fullscreen();
        _page = wanted;
        if (win.is_fullscreen() != (wanted || _before)) win.set_fullscreen(wanted || _before);
    }

private:
    bool _page = false, _before = false;
};

void dump_layout_rec(const brwsr::Browser& browser, const brwsr::LayoutBox* b, int depth) {
    if (!b) return;
    for (int i = 0; i < depth; ++i) std::printf("  ");
    const char* tag = (b->node && b->node->is_element()) ? b->node->tag.c_str() : "#text";
    std::string id = (b->node && b->node->is_element()) ? std::string(b->node->id_attr()) : "";
    std::string cls = (b->node && b->node->is_element()) ? std::string(b->node->attr("class")) : "";
    if (cls.size() > 40) cls.resize(40);
    const std::string style = b->node && b->node->is_element() ? std::string(b->node->attr("style")) : "";
    std::printf("<%s%s%s%s%s> [%.0f,%.0f %.0fx%.0f] disp=%d pos=%d fl=%d op=%.1f vis=%d bg=#%02x%02x%02x%02x m=%g,%g,%g,%g p=%g,%g,%g,%g runs=%zu ch=%zu%s%s\n",
                tag, id.empty() ? "" : "#", id.c_str(), cls.empty() ? "" : ".", cls.c_str(),
                b->border_box.x, b->border_box.y, b->border_box.w, b->border_box.h,
                static_cast<int>(b->style->display), static_cast<int>(b->style->position),
                static_cast<int>(b->style->float_mode), b->style->opacity, b->style->visible ? 1 : 0,
                b->style->background.r, b->style->background.g, b->style->background.b, b->style->background.a,
                b->mar_t, b->mar_r, b->mar_b, b->mar_l, b->pad_t, b->pad_r, b->pad_b, b->pad_l, b->inline_runs.size(), b->children.size(),
                style.empty() ? "" : " style=", style.c_str());
    for (const auto& ch : b->children) dump_layout_rec(browser, ch.get(), depth + 1);
    if (b->node && b->node->tag == "iframe") dump_layout_rec(browser, browser.frame_layout(*b->node), depth + 1);
}

bool parse_size(const char* s, int& w, int& h) {
    const char* x = std::strchr(s, 'x');
    if (!x) x = std::strchr(s, 'X');
    if (!x) return false;
    w = std::atoi(s);
    h = std::atoi(x + 1);
    return w >= 64 && h >= 64 && w <= 8192 && h <= 8192;
}

bool parse_point(const char* s, int& x, int& y) {
    const char* c = std::strchr(s, ',');
    if (!c) return false;
    x = std::atoi(s);
    y = std::atoi(c + 1);
    return true;
}

} // namespace

#ifdef BRWSR_KRNL
extern "C" // the startup code looks for the plain name
#endif
int main(int argc, char** argv) {
#ifdef _WIN32
    prime_windows_rivr_tls();
    install_windows_crash_report();
#else
    install_crash_report();
#endif
    std::string url = brwsr::kHomePage;
    std::string dump_png, dump_ppm, dump_bmp;
    std::string start_code, pre_eval_code, eval_code;
    std::string stream_rtmp_url;
    int stream_frames = 0;
    int tick_frames = 0;
    std::vector<std::pair<int, int>> clicks;
    int width = brwsr::kWindowWidth, height = brwsr::kWindowHeight;
    bool custom_size = false;
    float scroll_x = 0.0f, scroll_y = 0.0f;
    float dpr_override = 0.0f;
    float zoom_override = 0.0f;
    brwsr::DeviceProfile profile = brwsr::DeviceProfile::Desktop;
    bool headless = false;
    bool force_sw = false;
    bool dump_layout = false;

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--headless") == 0) {
            headless = true;
        } else if (std::strcmp(argv[i], "--no-mse") == 0) {
#ifdef _WIN32
            _putenv_s("BRWSR_NO_MSE", "1");
#else
            setenv("BRWSR_NO_MSE", "1", 1);
#endif
        } else if (std::strcmp(argv[i], "--dump-layout") == 0) {
            dump_layout = true;
            headless = true;
        } else if (std::strcmp(argv[i], "--sw") == 0) {
            force_sw = true;
        } else if (std::strcmp(argv[i], "--mobile") == 0) {
            profile = brwsr::DeviceProfile::Mobile;
            if (!custom_size) { width = 390; height = 844; }
        } else if (std::strcmp(argv[i], "--tablet") == 0) {
            profile = brwsr::DeviceProfile::Tablet;
            if (!custom_size) { width = 820; height = 1180; }
        } else if (std::strcmp(argv[i], "--dpr") == 0 && i + 1 < argc) {
            dpr_override = static_cast<float>(std::atof(argv[++i]));
        } else if (std::strcmp(argv[i], "--zoom") == 0 && i + 1 < argc) {
            zoom_override = static_cast<float>(std::atof(argv[++i]));
        } else if (std::strcmp(argv[i], "--width") == 0 && i + 1 < argc) {
            width = std::clamp(std::atoi(argv[++i]), 64, 8192);
            custom_size = true;
        } else if (std::strcmp(argv[i], "--height") == 0 && i + 1 < argc) {
            height = std::clamp(std::atoi(argv[++i]), 64, 8192);
            custom_size = true;
        } else if (std::strcmp(argv[i], "--scroll-x") == 0 && i + 1 < argc) {
            scroll_x = static_cast<float>(std::atof(argv[++i]));
        } else if (std::strcmp(argv[i], "--scroll-y") == 0 && i + 1 < argc) {
            scroll_y = static_cast<float>(std::atof(argv[++i]));
        } else if (std::strcmp(argv[i], "--click") == 0 && i + 1 < argc) {
            int cx = 0, cy = 0;
            if (parse_point(argv[++i], cx, cy)) clicks.emplace_back(cx, cy);
        } else if (std::strcmp(argv[i], "--tick-frames") == 0 && i + 1 < argc) {
            tick_frames = std::max(0, std::atoi(argv[++i]));
        } else if (std::strcmp(argv[i], "--start-eval") == 0 && i + 1 < argc) { // before the scripts of the page
            start_code = argv[++i];
            headless = true;
        } else if (std::strcmp(argv[i], "--pre-eval") == 0 && i + 1 < argc) {
            pre_eval_code = argv[++i];
            headless = true;
        } else if (std::strcmp(argv[i], "--eval") == 0 && i + 1 < argc) {
            eval_code = argv[++i];
            headless = true;
        } else if (std::strcmp(argv[i], "--stream-rtmp") == 0 && i + 1 < argc) {
            stream_rtmp_url = argv[++i];
        } else if (std::strcmp(argv[i], "--stream-frames") == 0 && i + 1 < argc) {
            stream_frames = std::max(1, std::atoi(argv[++i]));
            headless = true;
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
            custom_size = true;
        } else if (std::strcmp(argv[i], "-h") == 0 || std::strcmp(argv[i], "--help") == 0) {
            std::printf("usage: brwsr [url] [--mobile|--tablet] [--no-mse] [--dpr F] [--zoom F] [--size WxH] [--width W] [--height H] [--scroll-x X] [--scroll-y Y] [--click X,Y] [--tick-frames N] [--start-eval JS] [--eval JS] [--stream-rtmp rtmp(s)://...] [--stream-frames N] [--sw] [--headless] [--dump-png FILE] [--dump-ppm FILE] [--dump-bmp FILE] [--dump-layout]\n");
            return 0;
        } else if (argv[i][0] != '-') {
            url = argv[i];
        }
    }

    brwsr::set_active_device_tier(brwsr::MemoryProfile::detect(width, height).tier);

    if (headless) {
        brwsr::Browser browser(width, height, true, profile);
        if (dpr_override > 0.0f) browser.set_dpr(dpr_override);
        browser.js_engine().set_start_script(std::move(start_code));
        browser.navigate(url);
        if (zoom_override > 0.0f) browser.set_zoom(zoom_override, false);
        if (scroll_x > 0.0f) browser.set_scroll_x(scroll_x);
        if (scroll_y > 0.0f) browser.set_scroll_y(scroll_y);
        for (const auto& pt : clicks) {
            browser.click_at(pt.first, pt.second);
            browser.tick_frame(false, 1.0f / 60.0f);
            browser.update();
        }
        if (!pre_eval_code.empty()) {
            std::string res, err;
            if (!browser.js_engine().eval(pre_eval_code, &res, &err) && !err.empty()) {
                std::fprintf(stderr, "pre-eval error: %s\n", err.c_str());
            }
            browser.tick_frame(false, 1.0f / 60.0f);
            browser.update();
        }
        for (int f = 0; f < tick_frames; ++f) {
            browser.tick_frame(false, 1.0f / 60.0f);
            browser.update();
        }
        if (!eval_code.empty()) {
            std::string res, err;
            if (browser.js_engine().eval(eval_code, &res, &err)) {
                std::printf("%s\n", res.c_str());
            } else {
                std::fprintf(stderr, "eval error: %s\n", err.c_str());
            }
        }
        if (dump_layout) dump_layout_rec(browser, browser.layout_root(), 0);
        browser.render_software();
        const auto& sw = browser.software_renderer();
        if (!stream_rtmp_url.empty()) {
            brwsr::LiveBroadcaster broadcaster;
            broadcaster.set_screen_callback([&browser](media::FramebufferView& fb) -> bool {
                browser.render_software();
                const auto& r = browser.software_renderer();
                if (r.width() <= 0 || r.height() <= 0 || !r.pixels()) return false;
                fb.rgba = r.pixels();
                fb.width = static_cast<uint32_t>(r.width());
                fb.height = static_cast<uint32_t>(r.height());
                fb.stride = fb.width * 4u;
                return true;
            });
            brwsr::LiveStreamConfig cfg;
            cfg.url = stream_rtmp_url;
            cfg.width = static_cast<uint32_t>(std::max(64, (width & ~1)));
            cfg.height = static_cast<uint32_t>(std::max(64, (height & ~1)));
            cfg.fps = 30;
            cfg.capture_screen = true;
            if (!broadcaster.start(cfg)) {
                std::fprintf(stderr, "brwsr: RTMP stream failed: %s\n", broadcaster.last_error().c_str());
                return 1;
            }
            const int nframes = (stream_frames > 0) ? stream_frames : 30;
            for (int f = 0; f < nframes; ++f) {
                browser.tick_frame(false, 1.0f / 30.0f);
                browser.update();
                if (!broadcaster.step_capture()) break;
            }
            broadcaster.stop();
        }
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
    if (!win.create(BRWSR_NAME, width, height, !force_sw)) {
        std::fprintf(stderr, "brwsr: failed to create window (try --headless --dump-ppm out.ppm)\n");
        return 1;
    }

    brwsr::GlRenderer gl;
    const bool use_gl = !force_sw && win.has_gl() && gl.init();
#ifdef BRWSR_HAS_METAL
    brwsr::MetalRenderer metal;
    const bool use_metal = !force_sw && metal.init(win.metal_layer());
#endif

#ifndef BRWSR_KRNL
    // Multi-threaded interactive mode: Main Thread handles OS events, 120 FPS smooth scrolling,
    // pinch-zoom, live chrome/URL editing & GPU/SW compositing; Engine Thread handles HTTP/JS/layout.
    brwsr::AsyncBrowserHost host(win.width(), win.height(), profile);
    if (dpr_override > 0.0f) host.set_dpr(dpr_override);
#ifdef __APPLE__
    // A desktop window reports the pixel density of its display (2 on Retina) unless --dpr says otherwise
    const bool follow_backing_scale = dpr_override <= 0.0f && profile == brwsr::DeviceProfile::Desktop;
    float backing_scale = win.backing_scale();
    if (follow_backing_scale && backing_scale != 1.0f) host.set_dpr(backing_scale);
    // Metal draws at the pixel scale of its layer; without it the software frame is this much finer
    bool software_frames = true;
#ifdef BRWSR_HAS_METAL
    software_frames = !use_metal;
#endif
    if (software_frames) host.set_device_scale(win.backing_scale());
#endif
    if (zoom_override > 0.0f) host.set_initial_zoom(zoom_override);
#ifdef BRWSR_HAS_METAL
    if (use_metal) host.set_pixel_scale(metal.pixel_scale());
#endif
    host.navigate(url);
    win.set_title(host.window_title());

    brwsr::LiveBroadcaster live_broadcaster;
    if (!stream_rtmp_url.empty()) {
        live_broadcaster.set_screen_callback([&host](media::FramebufferView& fb) -> bool {
            host.render_software();
            const auto& r = host.software_renderer();
            if (r.width() <= 0 || r.height() <= 0 || !r.pixels()) return false;
            fb.rgba = r.pixels();
            fb.width = static_cast<uint32_t>(r.width());
            fb.height = static_cast<uint32_t>(r.height());
            fb.stride = fb.width * 4u;
            return true;
        });
        brwsr::LiveStreamConfig cfg;
        cfg.url = stream_rtmp_url;
        cfg.width = static_cast<uint32_t>(std::max(64, (win.width() & ~1)));
        cfg.height = static_cast<uint32_t>(std::max(64, (win.height() & ~1)));
        cfg.fps = 30;
        cfg.capture_screen = true;
        if (!live_broadcaster.start(cfg)) {
            std::fprintf(stderr, "brwsr: RTMP stream failed: %s\n", live_broadcaster.last_error().c_str());
        }
    }

    FullScreen full_screen;
    std::vector<brwsr::InputEvent> events;
    std::string last_title = host.window_title();
    std::string last_cursor;
    auto last_frame_time = std::chrono::steady_clock::now();
    int pending_wait_ms = 0;
    bool running = true;
    while (running) {
        events.clear();
        bool woke_from_wait = false;
        if (pending_wait_ms > 0) {
            win.wait_events(events, pending_wait_ms);
            pending_wait_ms = 0;
            woke_from_wait = true;
        } else {
            win.poll_events(events);
        }
        for (const auto& ev : events) {
            if (ev.type == brwsr::EventType::KeyDown && ev.key == brwsr::KeyCode::F11) {
                if (host.fills_window()) host.leave_fullscreen();
                else win.set_fullscreen(!win.is_fullscreen());
                continue;
            }
#ifdef __APPLE__
            if (ev.type == brwsr::EventType::Resize) {
                if (software_frames) host.set_device_scale(win.backing_scale());
                if (follow_backing_scale && win.backing_scale() != backing_scale) {
                    backing_scale = win.backing_scale();
                    host.set_dpr(backing_scale);
                }
            }
#endif
            if (!host.handle_event(ev)) {
                running = false;
                break;
            }
        }
        if (!running || host.closed()) break;

        auto now = std::chrono::steady_clock::now();
        float dt_sec = woke_from_wait
            ? (1.0f / 60.0f)
            : std::clamp(std::chrono::duration<float>(now - last_frame_time).count(), 0.001f, 0.1f);
        last_frame_time = now;

        const bool rendered = host.tick_compositor(true, dt_sec);
        full_screen.follow(win, host.fills_window());
        if (rendered) {
            std::string cur_title = host.window_title();
            if (cur_title != last_title) {
                win.set_title(cur_title);
                last_title = std::move(cur_title);
            }
            if (std::string cursor = host.cursor(); cursor != last_cursor) {
                win.set_cursor(cursor);
                last_cursor = std::move(cursor);
            }
#ifdef BRWSR_HAS_METAL
            if (use_metal) {
                host.set_pixel_scale(metal.pixel_scale());
                host.render_metal(metal);
                win.wait_vsync();
            } else
#endif
            if (use_gl) {
                host.render_gl(gl);
                win.swap_gl();
            } else {
                host.render_software();
                const auto& sw = host.software_renderer();
                win.present_rgba(sw.pixels(), sw.width(), sw.height());
            }
            // With VSync active, swap_gl()/present_rgba()/Metal's drawable queue pace the loop at full 60/120 Hz.
            // Never sleep_ms(8) after a VSync present (that drops 60 Hz down to 30 FPS!).
            if (!win.has_vsync()) {
                win.sleep_ms(4);
            }
        } else {
            int wms = host.idle_wait_ms();
            if (live_broadcaster.is_live() && wms > 16) wms = 16;
            pending_wait_ms = wms;
        }
        if (live_broadcaster.is_live()) {
            live_broadcaster.step_capture();
        }
    }

    live_broadcaster.stop();
    host.shutdown();
#else
    brwsr::Browser browser(win.width(), win.height(), false, profile);
    std::vector<brwsr::InputEvent> early; // came while the page was busy
    browser.set_cancel_check([&] {
        win.poll_events(early);
        return std::any_of(early.begin(), early.end(), [](const auto& ev) { return ev.type == brwsr::EventType::Quit; });
    });
    if (dpr_override > 0.0f) browser.set_dpr(dpr_override);
    browser.navigate(url);
    if (zoom_override > 0.0f) browser.set_zoom(zoom_override, false);
    win.set_title(browser.window_title());

    FullScreen full_screen;
    std::vector<brwsr::InputEvent> events;
    std::string last_title = browser.window_title();
    auto krnl_now_ms = []() -> int64_t {
        struct timespec ts{};
        if (::clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
        return static_cast<int64_t>(ts.tv_sec) * 1000LL + static_cast<int64_t>(ts.tv_nsec / 1000000L);
    };
    int64_t prev_frame_ms = krnl_now_ms();
    bool wait_next = false;
    bool running = true;
    while (running) {
        events = std::exchange(early, {});
        if (wait_next && events.empty()) {
            win.wait_events(events, 16);
            wait_next = false;
        } else {
            win.poll_events(events);
        }
        for (const auto& ev : events) {
            if (ev.type == brwsr::EventType::KeyDown && ev.key == brwsr::KeyCode::F11) {
                if (browser.fills_window()) browser.leave_fullscreen();
                else win.set_fullscreen(!win.is_fullscreen());
                continue;
            }
            if (!browser.handle_event(ev)) {
                running = false;
                break;
            }
        }
        if (!running) break;

        int64_t now_frame_ms = krnl_now_ms();
        float dt_sec = std::clamp(static_cast<float>(now_frame_ms - prev_frame_ms) * 0.001f, 0.001f, 0.1f);
        prev_frame_ms = now_frame_ms;
        full_screen.follow(win, browser.fills_window());
        if (browser.tick_frame(true, dt_sec)) {
            std::string cur_title = browser.window_title();
            if (cur_title != last_title) {
                win.set_title(cur_title);
                last_title = std::move(cur_title);
            }
            if (use_gl) {
                browser.render_gl(gl);
                win.swap_gl();
            } else {
                browser.render_software();
                const auto& sw = browser.software_renderer();
                win.present_rgba(sw.pixels(), sw.width(), sw.height());
            }
            if (!win.has_vsync()) {
                win.sleep_ms(4);
            }
        } else {
            wait_next = true;
        }
    }
#endif
#ifdef BRWSR_HAS_METAL
    metal.shutdown();
#endif
    gl.shutdown();
    win.destroy();
    return 0;
}
