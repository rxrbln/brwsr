// The scrollbars of the page itself: what hides them, when they show, and what the pointer does with them
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/async_host.h"
#include "browser/browser.h"
#include "browser/viewport_scrollbar.h"

#include <chrono>
#include <string>
#include <thread>
#include <vector>

void record_test_result(bool condition, const char* file, int line, const char* expr);

#define CHECK_BAR(expr) record_test_result((expr), __FILE__, __LINE__, #expr)

namespace {

brwsr::ViewportBarStyle style_of(const std::string& css) {
    brwsr::Browser b(800, 600, true);
    b.load_html("<!doctype html><style>" + css + "</style><div style='height:3000px'>a</div>", brwsr::Url::parse("https://a.test/"));
    b.update();
    return b.viewport_bar_style();
}

void styles() {
    const auto plain = style_of("");
    CHECK_BAR(plain.x && plain.y && !plain.thin && !plain.colored && !plain.dark);
    CHECK_BAR(!style_of("html { scrollbar-width: none }").y);
    CHECK_BAR(style_of("html { scrollbar-width: thin }").thin);
    CHECK_BAR(!style_of("body::-webkit-scrollbar { display: none }").y);
    const auto hidden = style_of("body { overflow: hidden }");
    CHECK_BAR(!hidden.x && !hidden.y);
    const auto clip_y = style_of("html { overflow-y: clip }");
    CHECK_BAR(clip_y.x && !clip_y.y);
    const auto colored = style_of("html { scrollbar-color: rgb(255, 0, 0) blue }");
    CHECK_BAR(colored.colored && colored.thumb == brwsr::Color::rgb(255, 0, 0));
    CHECK_BAR(style_of("body { background: #111 }").dark);
}

brwsr::ViewportBarGeometry long_page(float scroll_y) {
    brwsr::ViewportBarGeometry g;
    g.view = {0.0f, 0.0f, 800.0f, 600.0f};
    g.visible_w = 800.0f;
    g.visible_h = 600.0f;
    g.content_w = 800.0f;
    g.content_h = 6000.0f;
    g.scroll_y = scroll_y;
    return g;
}

void showing() {
    const brwsr::ViewportBarStyle st;
    brwsr::ViewportScrollbars bars;
    std::vector<brwsr::DrawCmd> cmds;
    bars.tick(long_page(0.0f), st, 0);
    bars.paint(cmds, long_page(0.0f), st);
    CHECK_BAR(cmds.empty()); // not before it scrolls
    CHECK_BAR(bars.wait_ms(0) < 0);

    CHECK_BAR(bars.tick(long_page(100.0f), st, 10)); // it scrolled
    bars.paint(cmds, long_page(100.0f), st);
    CHECK_BAR(!cmds.empty() && cmds.back().rect.x > 780.0f);
    CHECK_BAR(bars.wait_ms(10) == 1000);
    CHECK_BAR(!bars.tick(long_page(100.0f), st, 500)); // idle: nothing to paint
    CHECK_BAR(bars.wait_ms(1100) == 16);                // it fades
    CHECK_BAR(bars.tick(long_page(100.0f), st, 1150));
    CHECK_BAR(bars.tick(long_page(100.0f), st, 2000)); // gone, painted once more
    CHECK_BAR(bars.wait_ms(2000) < 0 && !bars.tick(long_page(100.0f), st, 2100));

    brwsr::ViewportBarGeometry short_page = long_page(0.0f);
    short_page.content_h = 500.0f;
    bars.scrolled(3000);
    CHECK_BAR(!bars.tick(short_page, st, 3000));
    cmds.clear();
    bars.paint(cmds, short_page, st);
    CHECK_BAR(cmds.empty());
}

void pointer() {
    const brwsr::ViewportBarStyle st;
    brwsr::ViewportScrollbars bars;
    const auto g = long_page(0.0f);
    float sx = 0.0f, sy = 0.0f;
    bool smooth = false;
    CHECK_BAR(!bars.press(400.0f, 300.0f, g, st, 0, sx, sy, smooth)); // the page has it
    CHECK_BAR(bars.hover(795.0f, 300.0f, g, st, 0));                   // widens near the edge
    CHECK_BAR(bars.opacity(5000) == 1.0f);                             // and stays
    CHECK_BAR(bars.press(795.0f, 300.0f, g, st, 0, sx, sy, smooth) && smooth && sy == 525.0f); // a page down on the track
    CHECK_BAR(bars.press(795.0f, 10.0f, g, st, 0, sx, sy, smooth) && !smooth && bars.dragging()); // the thumb
    CHECK_BAR(bars.drag(795.0f, 600.0f, g, st, sx, sy) && sy == g.max_y());
    CHECK_BAR(bars.drag(795.0f, -50.0f, g, st, sx, sy) && sy == 0.0f);
    CHECK_BAR(bars.release(100) && !bars.dragging());
    CHECK_BAR(bars.hover(400.0f, 300.0f, g, st, 100) && bars.opacity(1000) == 1.0f && bars.opacity(1500) == 0.0f);
}

#ifndef BRWSR_KRNL
// Rows of the right edge of the window that are not the page
int thumb_rows(brwsr::AsyncBrowserHost& host, int& first) {
    host.render_software();
    const auto& sw = host.software_renderer();
    const uint8_t* px = sw.pixels();
    int n = 0;
    first = -1;
    for (int y = 100; y < sw.height(); ++y) {
        const uint8_t* a = px + (static_cast<size_t>(y) * sw.width() + sw.width() - 6) * 4;
        const uint8_t* b = px + (static_cast<size_t>(y) * sw.width() + sw.width() - 40) * 4;
        if (a[0] != b[0] || a[1] != b[1] || a[2] != b[2]) {
            if (first < 0) first = y;
            ++n;
        }
    }
    return n;
}

void frames(brwsr::AsyncBrowserHost& host, int n) {
    for (int i = 0; i < n; ++i) {
        host.tick_compositor(false, 1.0f / 60.0f);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

void in_window() {
    brwsr::AsyncBrowserHost host(800, 600, brwsr::DeviceProfile::Desktop);
    host.navigate("data:text/html,<title>long</title><div style='height:6000px'>a</div>");
    for (int i = 0; i < 400 && host.window_title() != "long"; ++i) frames(host, 1);
    frames(host, 20);
    int first = 0;
    CHECK_BAR(thumb_rows(host, first) == 0); // not before it scrolls

    brwsr::InputEvent wheel;
    wheel.type = brwsr::EventType::MouseWheel;
    wheel.x = 400;
    wheel.y = 300;
    wheel.wheel_y = -5;
    host.handle_event(wheel);
    frames(host, 40);
    CHECK_BAR(host.scroll_y() > 0.0f);
    const int shown = thumb_rows(host, first);
    CHECK_BAR(shown > 20 && shown < 120);
    const int at = first;

    // A drag of the thumb to the end scrolls the page there
    brwsr::InputEvent ev;
    ev.type = brwsr::EventType::MouseMove;
    ev.x = 795;
    ev.y = at + 5;
    host.handle_event(ev);
    ev.type = brwsr::EventType::MouseDown;
    host.handle_event(ev);
    ev.type = brwsr::EventType::MouseMove;
    ev.y = 2000;
    host.handle_event(ev);
    ev.type = brwsr::EventType::MouseUp;
    host.handle_event(ev);
    frames(host, 4);
    CHECK_BAR(host.scroll_y() > 5000.0f);
    CHECK_BAR(thumb_rows(host, first) > 20 && first > at);

    // It goes when the pointer leaves and the page stays still
    ev.type = brwsr::EventType::MouseMove;
    ev.x = 400;
    ev.y = 300;
    host.handle_event(ev);
    for (int i = 0; i < 300 && thumb_rows(host, first) > 0; ++i) frames(host, 2);
    CHECK_BAR(thumb_rows(host, first) == 0);
    frames(host, 20);
    thumb_rows(host, first);
    CHECK_BAR(host.idle_wait_ms() > 16); // no frames while nothing fades
    host.shutdown();
}
#endif

} // namespace

void run_viewport_scrollbar_tests();
void run_viewport_scrollbar_tests() {
    styles();
    showing();
    pointer();
#ifndef BRWSR_KRNL
    in_window();
#endif
}
