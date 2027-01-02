// The scrollbars of the page itself: thin thumbs over the content that show while it scrolls
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/viewport_scrollbar.h"

#include "css/style.h"
#include "layout/layout.h"

#include <algorithm>
#include <chrono>
#include <cmath>

namespace brwsr {

namespace {

constexpr float kInset = 2.0f, kZone = 16.0f, kMinThumb = 24.0f;

float bar_width(const ViewportBarStyle& st, bool wide) {
    return st.thin ? (wide ? 8.0f : 5.0f) : (wide ? 11.0f : 7.0f);
}

bool hides(Overflow o) { return o == Overflow::Hidden || o == Overflow::Clip; }

float luminance(Color c) { return (0.2126f * c.r + 0.7152f * c.g + 0.0722f * c.b) / 255.0f; }

} // namespace

int64_t scrollbar_clock_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

ViewportBarStyle viewport_bar_style(const LayoutBox* root) {
    ViewportBarStyle out;
    if (!root) return out;
    const ComputedStyle& html = *root->style;
    const ComputedStyle* body = nullptr;
    for (const auto& ch : root->children)
        if (ch->node && ch->node->tag == "body") { body = &*ch->style; break; }

    // The window takes the overflow of the root element, or of the body when that of the root is visible
    const bool html_visible = html.overflow_x == Overflow::Visible && html.overflow_y == Overflow::Visible;
    const ComputedStyle& from = html_visible && body ? *body : html;
    out.x = !hides(from.overflow_x);
    out.y = !hides(from.overflow_y);
    for (const ComputedStyle* s : {&html, body}) {
        if (!s) continue;
        if (s->scrollbar_width == ScrollbarWidth::None || s->scrollbar_hidden) out.x = out.y = false;
        if (s->scrollbar_width == ScrollbarWidth::Thin) out.thin = true;
    }
    if (const ComputedStyle* s = html.scrollbar_colors ? &html : body && body->scrollbar_colors ? body : nullptr) {
        out.colored = true;
        out.thumb = s->scrollbar_colors->thumb;
    }

    // The background of the canvas, as the display list paints it
    Color bg = html.background;
    if (bg.transparent() && !html.bg && body) bg = body->background;
    const Color paper = canvas_color(html.dark);
    if (bg.transparent()) bg = paper;
    else if (bg.a < 255) {
        const float a = bg.a / 255.0f;
        bg = Color::rgb(clamp_u8(bg.r * a + paper.r * (1.0f - a)), clamp_u8(bg.g * a + paper.g * (1.0f - a)), clamp_u8(bg.b * a + paper.b * (1.0f - a)));
    }
    out.dark = luminance(bg) < 0.5f;
    return out;
}

ViewportScrollbars::Bar ViewportScrollbars::bar(Axis a, const ViewportBarGeometry& g, const ViewportBarStyle& st, bool wide) const {
    Bar b;
    const bool shown_x = st.x && g.max_x() > 0.0f, shown_y = st.y && g.max_y() > 0.0f;
    const Rect& v = g.view;
    if (a == Axis::Y && shown_y) {
        const float w = bar_width(st, wide), corner = shown_x ? bar_width(st, _near == Axis::X || _drag == Axis::X) + kInset : 0.0f;
        b.track = {v.x + v.w - kInset - w, v.y + kInset, w, v.h - 2.0f * kInset - corner};
        if (b.track.h < kMinThumb) return b;
        const float len = std::clamp(b.track.h * g.visible_h / g.content_h, kMinThumb, b.track.h);
        const float frac = std::clamp(g.scroll_y / g.max_y(), 0.0f, 1.0f);
        b.thumb = {b.track.x, b.track.y + (b.track.h - len) * frac, w, len};
        b.shown = true;
    } else if (a == Axis::X && shown_x) {
        const float h = bar_width(st, wide), corner = shown_y ? bar_width(st, _near == Axis::Y || _drag == Axis::Y) + kInset : 0.0f;
        b.track = {v.x + kInset, v.y + v.h - kInset - h, v.w - 2.0f * kInset - corner, h};
        if (b.track.w < kMinThumb) return b;
        const float len = std::clamp(b.track.w * g.visible_w / g.content_w, kMinThumb, b.track.w);
        const float frac = std::clamp(g.scroll_x / g.max_x(), 0.0f, 1.0f);
        b.thumb = {b.track.x + (b.track.w - len) * frac, b.track.y, len, h};
        b.shown = true;
    }
    return b;
}

ViewportScrollbars::Axis ViewportScrollbars::near(float x, float y, const ViewportBarGeometry& g, const ViewportBarStyle& st) const {
    const Rect& v = g.view;
    if (x < v.x || y < v.y || x >= v.x + v.w || y >= v.y + v.h) return Axis::None;
    if (bar(Axis::Y, g, st, true).shown && x >= v.x + v.w - kZone) return Axis::Y;
    if (bar(Axis::X, g, st, true).shown && y >= v.y + v.h - kZone) return Axis::X;
    return Axis::None;
}

float ViewportScrollbars::opacity(int64_t now) const {
    if (_near != Axis::None || _drag != Axis::None) return 1.0f;
    const int64_t t = now - _shown_ms;
    if (t < kHoldMs) return 1.0f;
    if (t >= kHoldMs + kFadeMs) return 0.0f;
    const float f = 1.0f - static_cast<float>(t - kHoldMs) / static_cast<float>(kFadeMs);
    return f * f * (3.0f - 2.0f * f);
}

bool ViewportScrollbars::tick(const ViewportBarGeometry& g, const ViewportBarStyle& st, int64_t now) {
    if (_painted_x >= 0.0f && (g.scroll_x != _painted_x || g.scroll_y != _painted_y) && (st.x || st.y)) _shown_ms = now;
    const float op = (bar(Axis::X, g, st, false).shown || bar(Axis::Y, g, st, false).shown) ? opacity(now) : 0.0f;
    const bool moved = g.scroll_x != _painted_x || g.scroll_y != _painted_y || g.content_w != _painted_w || g.content_h != _painted_h;
    const bool again = op != _painted_op || (op > 0.0f && (moved || _near != _painted_near));
    _painted_op = op;
    _painted_x = g.scroll_x;
    _painted_y = g.scroll_y;
    _painted_w = g.content_w;
    _painted_h = g.content_h;
    _painted_near = _near;
    return again;
}

int ViewportScrollbars::wait_ms(int64_t now) const {
    if (_near != Axis::None || _drag != Axis::None) return _painted_op < 1.0f ? 0 : -1;
    const int64_t t = now - _shown_ms;
    if (t < kHoldMs) return static_cast<int>(kHoldMs - t);
    if (t < kHoldMs + kFadeMs) return 16;
    return _painted_op > 0.0f ? 0 : -1;
}

void ViewportScrollbars::paint(std::vector<DrawCmd>& dst, const ViewportBarGeometry& g, const ViewportBarStyle& st) const {
    if (_painted_op <= 0.001f) return;
    const Color thumb = st.colored ? st.thumb : st.dark ? Color::rgba(255, 255, 255, 150) : Color::rgba(0, 0, 0, 120);
    const Color halo = st.dark ? Color::rgba(0, 0, 0, 60) : Color::rgba(255, 255, 255, 90);
    for (const Axis a : {Axis::Y, Axis::X}) {
        const bool wide = _near == a || _drag == a;
        const Bar b = bar(a, g, st, wide);
        if (!b.shown) continue;
        const float r = std::min(b.thumb.w, b.thumb.h) * 0.5f;
        if (wide) DisplayList::fill_rect_into(dst, b.track, st.dark ? Color::rgba(255, 255, 255, 24) : Color::rgba(0, 0, 0, 16), r, _painted_op);
        if (!st.colored) DisplayList::fill_rect_into(dst, {b.thumb.x - 1.0f, b.thumb.y - 1.0f, b.thumb.w + 2.0f, b.thumb.h + 2.0f}, halo, r + 1.0f, _painted_op);
        DisplayList::fill_rect_into(dst, b.thumb, thumb, r, _painted_op);
    }
}

bool ViewportScrollbars::hover(float x, float y, const ViewportBarGeometry& g, const ViewportBarStyle& st, int64_t now) {
    if (_drag != Axis::None) return false;
    const Axis n = near(x, y, g, st);
    if (n == _near) return false;
    if (n == Axis::None) _shown_ms = now; // it fades from now on
    _near = n;
    return true;
}

bool ViewportScrollbars::press(float x, float y, const ViewportBarGeometry& g, const ViewportBarStyle& st, int64_t now,
                               float& scroll_x, float& scroll_y, bool& smooth) {
    scroll_x = g.scroll_x;
    scroll_y = g.scroll_y;
    smooth = false;
    const Axis a = near(x, y, g, st);
    if (a == Axis::None) return false;
    const Bar b = bar(a, g, st, true);
    if (a == Axis::Y ? x < b.track.x - kInset || y >= b.track.y + b.track.h : y < b.track.y - kInset || x >= b.track.x + b.track.w) return false;
    _near = a;
    const float at = a == Axis::Y ? y : x, start = a == Axis::Y ? b.thumb.y : b.thumb.x, len = a == Axis::Y ? b.thumb.h : b.thumb.w;
    if (at >= start && at < start + len) {
        _drag = a;
        _grab = at - start;
    } else { // a page towards the pointer
        smooth = true;
        const float dir = at < start ? -1.0f : 1.0f;
        if (a == Axis::Y) scroll_y = std::clamp(g.scroll_y + dir * std::max(40.0f, g.visible_h * 0.875f), 0.0f, g.max_y());
        else scroll_x = std::clamp(g.scroll_x + dir * std::max(40.0f, g.visible_w * 0.875f), 0.0f, g.max_x());
    }
    _shown_ms = now;
    return true;
}

bool ViewportScrollbars::drag(float x, float y, const ViewportBarGeometry& g, const ViewportBarStyle& st, float& scroll_x, float& scroll_y) const {
    scroll_x = g.scroll_x;
    scroll_y = g.scroll_y;
    if (_drag == Axis::None) return false;
    const Bar b = bar(_drag, g, st, true);
    if (!b.shown) return true;
    if (_drag == Axis::Y) {
        const float room = b.track.h - b.thumb.h;
        if (room > 0.0f) scroll_y = std::clamp((y - _grab - b.track.y) / room, 0.0f, 1.0f) * g.max_y();
    } else {
        const float room = b.track.w - b.thumb.w;
        if (room > 0.0f) scroll_x = std::clamp((x - _grab - b.track.x) / room, 0.0f, 1.0f) * g.max_x();
    }
    return true;
}

bool ViewportScrollbars::release(int64_t now) {
    if (_drag == Axis::None) return false;
    _drag = Axis::None;
    _shown_ms = now;
    return true;
}

} // namespace brwsr
