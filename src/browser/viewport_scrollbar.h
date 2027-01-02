// The scrollbars of the page itself: thin thumbs over the content that show while it scrolls
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "core/color.h"
#include "gfx/display_list.h"

#include <cstdint>
#include <vector>

namespace brwsr {

struct LayoutBox;

// What the root element and the body say about the scrollbars of the window
struct ViewportBarStyle {
    bool x = true, y = true; // false: overflow hidden or clip, scrollbar-width: none, ::-webkit-scrollbar hidden
    bool thin = false;       // scrollbar-width: thin
    bool colored = false;    // scrollbar-color
    Color thumb;
    bool dark = false;       // the canvas is dark, so the thumb is light

    bool operator==(const ViewportBarStyle&) const = default;
};

ViewportBarStyle viewport_bar_style(const LayoutBox* root);
int64_t scrollbar_clock_ms(); // steady

// Where the page is shown and how far it goes, in window pixels and in CSS pixels
struct ViewportBarGeometry {
    Rect view;                          // of the page in the window
    float content_w = 0.0f, content_h = 0.0f;
    float visible_w = 0.0f, visible_h = 0.0f;
    float scroll_x = 0.0f, scroll_y = 0.0f;

    float max_x() const { return content_w - visible_w > 0.5f ? content_w - visible_w : 0.0f; }
    float max_y() const { return content_h - visible_h > 0.5f ? content_h - visible_h : 0.0f; }
};

// The thumbs show when the page scrolls, fade out a second after it stops and stay while the pointer is near
class ViewportScrollbars {
public:
    static constexpr int64_t kHoldMs = 1000, kFadeMs = 300;

    void scrolled(int64_t now) { _shown_ms = now; }
    // After a change of the scroll position, the page or the time: true if it must be painted again
    bool tick(const ViewportBarGeometry& g, const ViewportBarStyle& st, int64_t now);
    // How long until the next frame is needed; -1: none
    int wait_ms(int64_t now) const;
    float opacity(int64_t now) const;
    void paint(std::vector<DrawCmd>& dst, const ViewportBarGeometry& g, const ViewportBarStyle& st) const;

    // true if the thumb widened or narrowed
    bool hover(float x, float y, const ViewportBarGeometry& g, const ViewportBarStyle& st, int64_t now);
    // The pointer: true if it is taken, and then scroll_x and _y say where the page goes
    bool press(float x, float y, const ViewportBarGeometry& g, const ViewportBarStyle& st, int64_t now, float& scroll_x, float& scroll_y, bool& smooth);
    bool drag(float x, float y, const ViewportBarGeometry& g, const ViewportBarStyle& st, float& scroll_x, float& scroll_y) const;
    bool release(int64_t now);
    bool dragging() const { return _drag != Axis::None; }
    void reset() { *this = ViewportScrollbars(); } // another page

private:
    enum class Axis : uint8_t { None, X, Y };
    struct Bar {
        Rect track, thumb;
        bool shown = false;
    };
    Bar bar(Axis a, const ViewportBarGeometry& g, const ViewportBarStyle& st, bool wide) const;
    Axis near(float x, float y, const ViewportBarGeometry& g, const ViewportBarStyle& st) const;

    int64_t _shown_ms = -kHoldMs - kFadeMs;
    Axis _drag = Axis::None, _near = Axis::None;
    float _grab = 0.0f; // where the thumb was taken, from its start
    float _painted_op = 0.0f;
    float _painted_x = -1.0f, _painted_y = -1.0f, _painted_w = 0.0f, _painted_h = 0.0f;
    Axis _painted_near = Axis::None;
};

} // namespace brwsr
