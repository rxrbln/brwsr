// The parts of form controls that the system draws: check boxes, radio buttons, sliders, gauges and menu arrows
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/form_controls.h"
#include "core/str.h"
#include "html/dom.h"

#include <algorithm>
#include <cmath>
#include <memory>
#include <utility>

namespace brwsr {

namespace {

constexpr Color kLine = Color::rgb(118, 118, 118), kDark = Color::rgb(59, 59, 59), kTrack = Color::rgb(239, 239, 239);
constexpr Color kDarkLine = Color::rgb(133, 133, 133), kDarkOffLine = Color::rgb(98, 98, 98), kDarkOff = Color::rgb(54, 54, 54); // in the dark scheme

bool input_of_type(const Node& n, std::string_view type) { return n.tag == "input" && ascii_ieq(n.attr("type"), type); }

float number_of(const Node& n, std::string_view name, float other) {
    float v = other;
    return n.has_attr(name) && parse_float(n.attr(name), v) ? v : other;
}

// What a mark on the accent color is drawn in: white as long as that has a contrast of 3 (WCAG 2.1)
Color mark_color(Color accent) {
    const auto linear = [](uint8_t c) { const float v = c / 255.0f; return v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f); };
    const float light = 0.2126f * linear(accent.r) + 0.7152f * linear(accent.g) + 0.0722f * linear(accent.b);
    return 1.05f / (light + 0.05f) >= 3.0f ? Color::white() : kDark;
}

Rect middle_square(const Rect& r) {
    const float side = std::min(r.w, r.h);
    return {r.x + (r.w - side) * 0.5f, r.y + (r.h - side) * 0.5f, side, side};
}

void frame(std::vector<DrawCmd>& out, const Rect& r, Color c, float radius, float op) {
    DrawCmd cmd;
    cmd.op = DrawOp::BorderRect;
    cmd.rect = r;
    cmd.radii = CornerRadii::uniform(radius);
    cmd.opacity = op;
    cmd.bt = cmd.br = cmd.bb = cmd.bl = 1.0f;
    cmd.ct = cmd.cr = cmd.cb = cmd.cl = c;
    out.push_back(std::move(cmd));
}

// A line through the three points, with a sharp corner
void bent_line(std::vector<DrawCmd>& out, const std::pair<float, float> (&p)[3], float width, Color c, float op) {
    const bool layer = c.a < 255; // the two parts overlap
    if (layer) {
        auto params = std::make_shared<LayerParams>();
        params->opacity = op * (c.a / 255.0f);
        out.push_back(DisplayList::push_layer_cmd(std::move(params)));
        c.a = 255;
        op = 1.0f;
    }
    const float a = std::atan2(p[1].second - p[0].second, p[1].first - p[0].first), b = std::atan2(p[2].second - p[1].second, p[2].first - p[1].first);
    const float over = width * 0.5f * std::fabs(std::tan((b - a) * 0.5f));
    for (int i = 0; i < 2; ++i) {
        const auto [x, y] = p[i];
        const float angle = i == 0 ? a : b, len = std::hypot(p[i + 1].first - x, p[i + 1].second - y);
        const float m[6] = {std::cos(angle), std::sin(angle), -std::sin(angle), std::cos(angle), x, y};
        const Rect r{i == 0 ? 0.0f : -over, -width * 0.5f, len + over, width};
        DisplayList::push_transform_into(out, Planar(m), r);
        DisplayList::fill_rect_into(out, r, c, 0.0f, op);
        DisplayList::pop_transform_into(out);
    }
    if (layer) DisplayList::pop_layer_into(out);
}

void paint_check(const Node& n, const Rect& box, bool dark, Color accent, std::vector<DrawCmd>& out, float op) {
    const bool radio = input_of_type(n, "radio"), off = n.is_disabled(), half = !radio && n.is_indeterminate(), on = half || n.is_checked();
    const Rect r = middle_square(box);
    const Color grey = dark ? kDarkOffLine : Color::rgb(209, 209, 209), line = off ? grey : dark ? kDarkLine : kLine;
    const Color paper = off ? (dark ? kDark : Color::rgb(248, 248, 248)) : on ? mark_color(accent) : dark ? kDark : Color::white();
    if (off) accent = dark ? Color::rgb(117, 117, 117) : grey;
    if (radio) {
        DisplayList::fill_rect_into(out, r, paper, r.w * 0.5f, op);
        frame(out, r, on ? accent : line, r.w * 0.5f, op);
        if (on) DisplayList::fill_rect_into(out, {r.x + r.w * 0.2f, r.y + r.w * 0.2f, r.w * 0.6f, r.w * 0.6f}, accent, r.w * 0.3f, op);
        return;
    }
    DisplayList::fill_rect_into(out, r, on ? accent : paper, 2.0f, op);
    if (!on) return frame(out, r, line, 2.0f, op);
    const Color mark = off && !dark ? Color::rgb(237, 237, 237) : paper;
    if (half) DisplayList::fill_rect_into(out, {r.x + r.w * 0.2f, r.y + r.w * 0.425f, r.w * 0.6f, r.w * 0.15f}, mark, r.w * 0.075f, op);
    else bent_line(out, {{r.x + r.w * 0.2f, r.y + r.w * 0.5f}, {r.x + r.w * 0.4f, r.y + r.w * 0.7f}, {r.x + r.w * 0.8f, r.y + r.w * 0.2f}}, r.w * 0.16f, mark, op);
}

void paint_slider(const LayoutBox& box, const Node& n, Color accent, std::vector<DrawCmd>& out, float op) {
    const ComputedStyle& st = box.style;
    const Rect bb = box.border_box;
    Rect cb = box.content_box;
    if (bb.h <= bb.w) { // between ::before and ::after
        float from = cb.x, to = cb.x + cb.w;
        const float middle = cb.x + cb.w * 0.5f;
        const auto add = [&](const Rect& r) { if (r.x + r.w * 0.5f < middle) from = std::max(from, r.x + r.w); else to = std::min(to, r.x); };
        for (const InlineRun& run : box.inline_runs) add(run.rect);
        for (const auto& ch : box.children) if (ch->style->position != Position::Absolute && ch->style->position != Position::Fixed) add(ch->border_box);
        cb.x = from;
        cb.w = std::max(0.0f, to - from);
    }
    const float lo = number_of(n, "min", 0.0f), hi = std::max(lo, number_of(n, "max", 100.0f));
    float value = (lo + hi) * 0.5f;
    parse_float(n.get_control_value(), value);
    float part = hi > lo ? std::clamp((value - lo) / (hi - lo), 0.0f, 1.0f) : 0.0f;
    const bool off = n.is_disabled(), turned = st.writing_mode != WritingMode::HorizontalTb, upright = turned || bb.h > bb.w;
    const bool from_end = upright ? !turned || st.direction == Direction::Rtl : st.direction == Direction::Rtl;
    const float thick = upright ? cb.w : cb.h, length = upright ? cb.h : cb.w, knob = std::min({16.0f * st.zoom, thick, length});
    if (from_end) part = 1.0f - part;
    const float at = part * (length - knob) + knob * 0.5f; // the middle of the knob
    const bool dark = !off && mark_color(accent) == kDark;
    if (off) accent = st.dark ? Color::rgb(117, 117, 117) : Color::rgb(203, 203, 203);
    if (!st.appearance_none) {
        const float t = std::min(8.0f * st.zoom, thick);
        const Rect track = upright ? Rect{cb.x + (cb.w - t) * 0.5f, bb.y + 1.0f, t, bb.h - 2.0f} : Rect{bb.x + 1.0f, cb.y + (cb.h - t) * 0.5f, bb.w - 2.0f, t};
        DisplayList::push_clip_into(out, track, t * 0.5f);
        DisplayList::fill_rect_into(out, track, off ? (st.dark ? kDarkOff : Color::rgb(250, 250, 250)) : dark ? kDark : kTrack, 0.0f, op);
        Rect done = track;
        if (upright) {
            const float y = cb.y + at;
            done = from_end ? Rect{track.x, y, t, track.y + track.h - y} : Rect{track.x, track.y, t, y - track.y};
        } else {
            const float x = cb.x + at;
            done = from_end ? Rect{x, track.y, track.x + track.w - x, t} : Rect{track.x, track.y, x - track.x, t};
        }
        DisplayList::fill_rect_into(out, done, accent, 0.0f, op);
        DisplayList::pop_clip_into(out);
        frame(out, track, dark ? kDarkLine : off && st.dark ? kDarkOffLine : Color::rgba(118, 118, 118, off ? 77 : 128), t * 0.5f, op);
    }
    const Rect circle = upright ? Rect{cb.x + (cb.w - knob) * 0.5f, cb.y + at - knob * 0.5f, knob, knob} : Rect{cb.x + at - knob * 0.5f, cb.y + (cb.h - knob) * 0.5f, knob, knob};
    DisplayList::fill_rect_into(out, circle, accent, knob * 0.5f, op);
}

// HTML 4.10.14: green in the best of the regions below `low`, above `high` and between, yellow next to it, else red
Color meter_color(const Node& n, float lo, float hi, float value, bool dark) {
    const float low = std::clamp(number_of(n, "low", lo), lo, hi), high = std::clamp(number_of(n, "high", hi), low, hi);
    const float best = std::clamp(number_of(n, "optimum", (lo + hi) * 0.5f), lo, hi);
    const int away = best < low    ? (value <= low ? 0 : value <= high ? 1 : 2)
                     : best > high ? (value >= high ? 0 : value >= low ? 1 : 2)
                                   : (value < low || value > high ? 1 : 0);
    if (dark) return away == 0 ? Color::rgb(116, 179, 116) : away == 1 ? Color::rgb(242, 200, 18) : Color::rgb(233, 143, 109);
    return away == 0 ? Color::rgb(16, 124, 16) : away == 1 ? Color::rgb(255, 185, 0) : Color::rgb(216, 59, 1);
}

void paint_gauge(const LayoutBox& box, const Node& n, Color accent, std::vector<DrawCmd>& out, float op) {
    const ComputedStyle& st = box.style;
    const bool meter = n.tag == "meter", system = st.native_frame;
    const float lo = meter ? number_of(n, "min", 0.0f) : 0.0f;
    float hi = number_of(n, "max", 1.0f), value = lo;
    if (meter) hi = std::max(lo, hi);
    else if (hi <= 0.0f) hi = 1.0f;
    const bool known = parse_float(n.attr("value"), value) || meter;
    value = std::clamp(value, lo, hi);
    Rect r = box.content_box;
    float radius = 0.0f;
    if (system) {
        const float h = r.h * 0.5f, top = (r.h - h) * 0.5f;
        r.y += meter ? std::ceil(top) : top;
        r.h = h;
        radius = h * 0.5f;
    }
    if (r.empty()) return;
    if (radius > 0.0f) DisplayList::push_clip_into(out, r, radius);
    DisplayList::fill_rect_into(out, r, system ? (st.dark ? kDark : kTrack) : Color::rgb(128, 128, 128), 0.0f, op);
    const float done = known && hi > lo ? r.w * (value - lo) / (hi - lo) : 0.0f;
    const Color fill = meter ? meter_color(n, lo, hi, value, st.dark) : system ? accent : Color::rgb(0, 128, 0);
    DisplayList::fill_rect_into(out, {st.direction == Direction::Rtl ? r.x + r.w - done : r.x, r.y, done, r.h}, fill, 0.0f, op);
    if (radius > 0.0f) DisplayList::pop_clip_into(out);
    if (system) frame(out, r, st.dark ? kDarkLine : meter ? Color::rgb(203, 203, 203) : Color::rgba(118, 118, 118, 128), radius, op);
}

} // namespace

Color color_or(const ComputedStyle& st, std::string_view prop, Color other) {
    const std::string* said = st.svg.find(prop);
    Color c;
    return said && parse_css_color_with_current(*said, st.color, c) ? c : other;
}

bool is_push_button(const Node& n) {
    if (n.tag == "button") return true;
    const std::string_view type = n.tag == "input" ? n.attr("type") : std::string_view();
    return ascii_ieq(type, "submit") || ascii_ieq(type, "button") || ascii_ieq(type, "reset") || ascii_ieq(type, "file"); // the button in it
}

// The own colors of a menu and of a disabled button are for the frames of pages
FrameColors frame_colors(const Node& n, const ComputedStyle& st) {
    const bool button = is_push_button(n), off = st.background.a < 255, menu = n.tag == "select";
    if (!st.dark) return {menu && !off ? Color::white() : button && off ? Color::rgb(238, 238, 238) : Color(st.background), Color::rgba(118, 118, 118, st.border_top_color.a)};
    if (button) return off ? FrameColors{kDarkOff, kDarkOff} : FrameColors{st.background, st.background};
    if (menu && off) return {Color::rgb(46, 46, 46), Color::rgb(74, 74, 74)};
    return {kDark, off ? kDarkOffLine : kDarkLine};
}

bool replaces_frame(const LayoutBox& box) {
    const Node* n = box.node;
    return n && n->is_element() && !box.generated && !box.style->appearance_none && (input_of_type(*n, "checkbox") || input_of_type(*n, "radio") || input_of_type(*n, "range"));
}

Rect color_well(const Rect& c) { return {c.x + 2.0f, c.y + 4.0f, std::max(0.0f, c.w - 4.0f), std::max(0.0f, c.h - 8.0f)}; }

void paint_form_control(const LayoutBox& box, std::vector<DrawCmd>& out, float op) {
    const Node* n = box.node;
    if (!n || !n->is_element() || box.generated || box.border_box.empty()) return;
    const ComputedStyle& st = box.style;
    const Color accent = color_or(st, "accent-color", st.dark ? Color::rgb(153, 200, 255) : Color::rgb(0, 117, 255));
    if (input_of_type(*n, "range")) return paint_slider(box, *n, accent, out, op);
    if (replaces_frame(box)) return paint_check(*n, box.border_box, st.dark, accent, out, op);
    if (input_of_type(*n, "color")) {
        const Rect well = color_well(box.content_box);
        if (well.empty()) return;
        Color shown = Color::black();
        parse_css_color_with_current(n->get_control_value(), shown, shown);
        DisplayList::fill_rect_into(out, well, shown, 0.0f, op);
        return frame(out, well, Color::rgb(119, 119, 119), 0.0f, op);
    }
    if (n->tag == "progress" || n->tag == "meter") return paint_gauge(box, *n, accent, out, op);
    if (n->tag == "select" && box.border_box.w > 20.0f && !st.appearance_none && n->list_rows() == 0) {
        const float x = st.direction == Direction::Rtl ? box.border_box.x + st.border_left + 8.0f : box.border_box.x + box.border_box.w - st.border_right - 8.0f, y = std::floor(box.border_box.y + box.border_box.h * 0.5f) + 2.0f;
        bent_line(out, {{x - 4.0f, y - 4.0f}, {x, y}, {x + 4.0f, y - 4.0f}}, 2.0f, st.color, op);
    }
}

} // namespace brwsr
