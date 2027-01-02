// LayoutBox tree to viewport-independent layered DisplayList painter
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/paint.h"
#include "layout/media_bar.h"
#include "layout/space3d.h"
#include "core/stack.h"
#include "core/str.h"
#include "core/text.h"
#include "core/url.h"
#include "gfx/canvas.h"
#include "gfx/display_index.h"
#include "gfx/form_controls.h"
#include "gfx/moving_layers.h"
#include "gfx/path_raster.h"
#include "gfx/gl_tex_retire.h"
#include "gfx/layer_ops.h"
#include "gfx/svg.h"
#include "gfx/sw_raster.h"
#include "gfx/tile_cache.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <unordered_map>
#ifndef BRWSR_KRNL
#include <mutex>
#endif

namespace brwsr {

namespace {

bool is_flex_or_grid_container(const LayoutBox& box) {
    Display d = box.style->display;
    return d == Display::Flex || d == Display::InlineFlex ||
           d == Display::Grid || d == Display::InlineGrid;
}

bool establishes_stacking_context(const LayoutBox& box, bool is_root, bool parent_flex_or_grid = false) {
    if (is_root) return true;
    const auto& st = *box.style;
    if (st.position == Position::Fixed || st.position == Position::Sticky) return true;
    // CSS 2.1 §9.9 + CSS Flexbox L1 §5.4 + CSS Grid L1 §5.4:
    // Positioned boxes OR flex/grid items with non-auto z-index establish stacking contexts.
    if (!st.z_index_auto && (st.position != Position::Static || parent_flex_or_grid)) return true;
    // CSS Color 3 / Filter Effects L1-2 / Compositing L1 / Containment L2 / Transforms L1:
    // Note: overflow: hidden/scroll/auto does NOT establish a stacking context (CSS 2.1 §9.9.1).
    if (st.opacity < 1.0f || st.isolate || st.mix_blend_mode != BlendMode::Normal ||
        st.backdrop_filters || st.clip_path->kind != ClipPath::Kind::None ||
        st.filters || st.mask)
        return true;
    return has_3d_context(box);
}

struct ClipEntry {
    Rect        rect;
    CornerRadii radii{};
    bool        applies_to_abs = false;
};

bool box_clip_rect(const LayoutBox& box, Rect& out_pb, CornerRadii& out_radii) {
    const auto& st = *box.style;
    const auto of_type = [&](const char* type) { return ascii_ieq(box.node->attr("type"), type); };
    const bool is_form_clip = box.node && box.node->is_element() &&
                              (box.node->tag == "textarea" || box.node->tag == "select" ||
                               (box.node->tag == "input" && !of_type("checkbox") && !of_type("radio") && !of_type("range")));
    // CSS Overflow L3 §3.1: `overflow-x: clip` with `overflow-y: visible` (and vice versa)
    // clips ONLY the clipped axis, leaving the visible axis unclipped. Scroll-container values
    // (`hidden`/`scroll`/`auto`) already compute the opposite axis to `auto`/`hidden` in style.cc.
    const bool is_root_or_body = box.node && box.node->is_root_or_body();
    const bool fallback_both = (st.overflow_x == Overflow::Visible && st.overflow_y == Overflow::Visible &&
                                st.overflow != Overflow::Visible);
    const bool clip_x = is_form_clip || fallback_both || (st.overflow_x != Overflow::Visible);
    // CSS Overflow L3 §3.2: overflow on <html>/<body> propagates to the viewport rather than
    // clipping document content in document space (e.g. `html { height: 100%; overflow-x: hidden }`).
    const bool clip_y = !is_root_or_body && (is_form_clip || fallback_both || (st.overflow_y != Overflow::Visible));
    if (!clip_x && !clip_y) return false;
    // A picture has nothing to clip, it is drawn in its box
    if (st.overflow_x == Overflow::Clip && box.children.empty() && box.inline_runs.empty() && !is_form_clip) return false;

    const Rect bb = box.border_box, edge = box.clip_edge();
    constexpr float kUnclippedMin = -1e6f;
    constexpr float kUnclippedSpan = 2e6f;
    out_pb = {
        clip_x ? edge.x : kUnclippedMin,
        clip_y ? edge.y : kUnclippedMin,
        clip_x ? edge.w : kUnclippedSpan,
        clip_y ? edge.h : kUnclippedSpan
    };
    if (clip_x && clip_y) {
        const CornerRadii outer = st.resolve_border_radii(bb.w, bb.h);
        out_radii = outer.grown(bb.y - edge.y, edge.x + edge.w - bb.x - bb.w, edge.y + edge.h - bb.y - bb.h, bb.x - edge.x);
    } else {
        out_radii = CornerRadii::zero();
    }
    return true;
}

void accumulate_subtree_bounds(const LayoutBox& box, bool stop_at_positioned,
                               float& x0, float& y0, float& x1, float& y1) {
    if (stack_low()) return;
    const Rect& r = box.border_box;
    if (r.w > 0.0f && r.h > 0.0f) {
        x0 = std::min(x0, r.x);
        y0 = std::min(y0, r.y);
        x1 = std::max(x1, r.x + r.w);
        y1 = std::max(y1, r.y + r.h);
        if (box.image) {
            const Rect p = box.picture_rect();
            x0 = std::min(x0, p.x);
            y0 = std::min(y0, p.y);
            x1 = std::max(x1, p.x + p.w);
            y1 = std::max(y1, p.y + p.h);
        }
    }
    const bool pfg = is_flex_or_grid_container(box);
    for (const auto& ch : box.children) {
        const auto& cst = *ch->style;
        if (cst.visually_hidden || cst.opacity <= 0.0f) continue;
        if (stop_at_positioned && (cst.position != Position::Static || establishes_stacking_context(*ch, false, pfg)))
            continue;
        accumulate_subtree_bounds(*ch, stop_at_positioned, x0, y0, x1, y1);
    }
}

Rect compute_subtree_bounds(const LayoutBox& box, bool stop_at_positioned) {
    float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
    accumulate_subtree_bounds(box, stop_at_positioned, x0, y0, x1, y1);
    if (x1 <= x0 || y1 <= y0) return {0.0f, 0.0f, 0.0f, 0.0f};
    return {x0, y0, x1 - x0, y1 - y0};
}

std::vector<ClipEntry> filter_clips_for(Position pos, const std::vector<ClipEntry>& active) {
    if (active.empty() || pos == Position::Fixed) return {};
    if (pos != Position::Absolute) return active;
    std::vector<ClipEntry> out;
    for (const auto& ce : active) {
        if (ce.applies_to_abs) out.push_back(ce);
    }
    return out;
}

void sort_children_for_paint(const LayoutBox& parent, std::vector<const LayoutBox*>& ordered) {
    ordered.clear();
    ordered.reserve(parent.children.size());
    for (const auto& ch : parent.children) ordered.push_back(ch.get());
    const bool pfg = is_flex_or_grid_container(parent);
    if (pfg) {
        std::stable_sort(ordered.begin(), ordered.end(), [](const LayoutBox* a, const LayoutBox* b) {
            int oa = (a->style->position == Position::Absolute || a->style->position == Position::Fixed) ? 0 : a->style->order;
            int ob = (b->style->position == Position::Absolute || b->style->position == Position::Fixed) ? 0 : b->style->order;
            if (oa != ob) return oa < ob;
            return a->dom_order < b->dom_order;
        });
    } else {
        std::stable_sort(ordered.begin(), ordered.end(), [](const LayoutBox* a, const LayoutBox* b) {
            return a->dom_order < b->dom_order;
        });
    }
}

template <typename Fn>
void for_each_paint_child(const LayoutBox& parent, Fn&& fn) {
    if (!parent.children_need_sort) {
        for (const auto& ch : parent.children) if (!ch->in_picture) fn(ch.get());
        return;
    }
    std::vector<const LayoutBox*> ordered;
    sort_children_for_paint(parent, ordered);
    for (const LayoutBox* ch : ordered) if (!ch->in_picture) fn(ch);
}

// Puts a gradient into a box: its line, and stops at rising positions (CSS Images 4, 3.5)
std::shared_ptr<GpuGradientParams> build_gpu_gradient_params(const CssGradient& grad, float w, float h, CornerRadii radii, float opacity) {
    using Extent = CssGradient::Extent;
    auto gp = std::make_shared<GpuGradientParams>();
    gp->repeating = grad.repeating;
    gp->radii = radii;
    gp->opacity = opacity;
    constexpr float kDegree = 0.017453292519943295f;
    auto resolve = [&](const Length& l, float ref) { return l.resolve(ref, 16.0f, 16.0f, w, h); };

    float length = 1.0f; // of the line, in pixels
    if (grad.type == CssGradient::Type::Linear) {
        float dx = std::sin(grad.angle_deg * kDegree), dy = -std::cos(grad.angle_deg * kDegree);
        if (grad.corner_x) { // the middle color goes through the two other corners
            const float d = std::max(1e-6f, std::hypot(w, h));
            dx = static_cast<float>(grad.corner_x) * h / d;
            dy = static_cast<float>(grad.corner_y) * w / d;
        }
        length = std::max(1e-3f, std::fabs(w * dx) + std::fabs(h * dy));
        gp->kind = GpuGradientKind::Linear;
        gp->x0 = (w - dx * length) * 0.5f;
        gp->y0 = (h - dy * length) * 0.5f;
        gp->x1 = (w + dx * length) * 0.5f;
        gp->y1 = (h + dy * length) * 0.5f;
    } else {
        gp->x0 = resolve(grad.center_x, w);
        gp->y0 = resolve(grad.center_y, h);
    }
    if (grad.type == CssGradient::Type::Conic) {
        gp->kind = GpuGradientKind::Conic;
        gp->x1 = grad.angle_deg * kDegree;
    } else if (grad.type == CssGradient::Type::Radial) {
        gp->kind = GpuGradientKind::Radial;
        const bool far = grad.extent == Extent::FarthestSide || grad.extent == Extent::FarthestCorner;
        const bool corner = grad.extent == Extent::ClosestCorner || grad.extent == Extent::FarthestCorner;
        auto side = [&](float at, float size) {
            const float a = std::fabs(at), b = std::fabs(size - at);
            return far ? std::max(a, b) : std::min(a, b);
        };
        float rx = side(gp->x0, w), ry = side(gp->y0, h);
        if (!grad.rx.is_auto()) {
            rx = resolve(grad.rx, w);
            ry = resolve(grad.ry, grad.circle ? w : h);
        } else if (grad.circle) {
            rx = ry = corner ? std::hypot(rx, ry) : far ? std::max(rx, ry) : std::min(rx, ry);
        } else if (corner) { // with the ratio that the sides give
            rx *= std::sqrt(2.0f);
            ry *= std::sqrt(2.0f);
        }
        gp->x1 = std::max(1e-3f, rx);
        gp->y1 = std::max(1e-3f, ry);
        length = gp->x1;
    }

    // Positions: the ends, none before an earlier one, the others evenly between their neighbours
    struct At { float pos; bool known; };
    std::vector<At> at;
    for (const CssGradient::Stop& s : grad.stops) at.push_back({s.at.is_auto() ? 0.0f : resolve(s.at, length) / length, !s.at.is_auto()});
    if (at.empty()) return gp;
    if (!at.back().known) at.back() = {1.0f, true};
    if (!at.front().known) at.front() = {0.0f, true};
    float last = at.front().pos;
    for (At& a : at) if (a.known) last = a.pos = std::max(last, a.pos);
    for (size_t i = 1; i < at.size(); ++i) {
        if (at[i].known) continue;
        size_t next = i;
        while (!at[next].known) ++next;
        const float from = at[i - 1].pos, step = (at[next].pos - from) / static_cast<float>(next - i + 1);
        for (float k = 1.0f; i < next; ++i, k += 1.0f) at[i].pos = from + step * k;
    }

    // Other color spaces and hints become short straight pieces
    const bool plain = grad.space == color_detail::Space::Srgb;
    size_t curved = 0;
    for (size_t i = 1; i < at.size(); ++i) curved += !grad.stops[i].hint && (!plain || grad.stops[i - 1].hint);
    const size_t room = static_cast<size_t>(kMaxGpuGradientStops);
    const size_t pieces = curved ? std::clamp<size_t>((room - std::min(room, at.size())) / curved + 1, 4, 12) : 1;
    size_t before = 0; // the last stop with a color
    for (size_t i = 0; i < at.size(); ++i) {
        const CssGradient::Stop& s = grad.stops[i];
        if (s.hint) continue;
        const bool hinted = i > 0 && grad.stops[i - 1].hint;
        const float a = at[before].pos, span = at[i].pos - a;
        const Color from = grad.stops[before].color;
        if (i > 0 && (hinted || !plain) && span > 0.0f && from != s.color) {
            const float middle = hinted ? (at[i - 1].pos - a) / span : 0.5f;
            for (size_t k = 1; k < pieces; ++k) {
                const float t = static_cast<float>(k) / static_cast<float>(pieces);
                const float way = middle <= 0.0f ? 1.0f : middle >= 1.0f ? 0.0f : std::pow(t, std::log(0.5f) / std::log(middle));
                gp->stops.push_back({color_detail::mix_colors(grad.space, grad.hue, from, s.color, 1.0f - way, way), a + span * t});
            }
        }
        gp->stops.push_back({s.color, at[i].pos});
        before = i;
    }
    return gp;
}

bool push_clip_path_if_any(const LayoutBox& box, std::vector<DrawCmd>& out) {
    const ClipPath::Kind kind = box.style->clip_path->kind;
    if (kind == ClipPath::Kind::None || kind == ClipPath::Kind::Url) return false;
    const ClipOutline edge = box.clip_outline();
    const Rect& b = edge.bounds;
    if (edge.kind == ClipOutline::Kind::Box || b.empty()) {
        DisplayList::push_clip_into(out, b, edge.radii);
        return true;
    }
    auto geo = std::make_shared<ClipGeo>();
    geo->even_odd = edge.even_odd;
    if (edge.kind == ClipOutline::Kind::Ellipse) {
        geo->rx = b.w * 0.5f, geo->ry = b.h * 0.5f;
        geo->cx = b.x + geo->rx, geo->cy = b.y + geo->ry;
        geo->shape = geo->rx == geo->ry ? ClipShape::Circle : ClipShape::Ellipse;
    } else {
        // One outline: the way to the next part and back cancels out in both fill rules
        geo->shape = ClipShape::Polygon;
        for (const Subpath& part : edge.parts) {
            geo->poly.insert(geo->poly.end(), part.pts.begin(), part.pts.end());
            if (edge.parts.size() == 1) break;
            geo->poly.push_back(part.pts.front());
            if (&part != &edge.parts.front()) geo->poly.push_back(edge.parts.front().pts.front());
        }
    }
    DisplayList::push_clip_geo_into(out, b, std::move(geo));
    return true;
}

// Two lines across the corner, each with a light edge
void paint_resize_grip(const LayoutBox& box, std::vector<DrawCmd>& out, float op) {
    bool x = false, y = false;
    const Rect grip = box.resize_grip(x, y);
    if (grip.empty() || op <= 0.001f) return;
    const Rect b = box.border_box;
    DisplayList::push_clip_into(out, b, box.style->resolve_border_radii(b.w, b.h));
    const bool left = grip.x + grip.w * 0.5f < b.x + b.w * 0.5f;
    const float right = grip.x + grip.w - 2.0f, bottom = grip.y + grip.h - 2.0f;
    for (const int length : {8, 4}) {
        for (int i = 0; i < length; ++i) {
            const float px = left ? grip.x + 2.0f + static_cast<float>(i) : right - static_cast<float>(i), py = bottom - static_cast<float>(length - 1 - i);
            DisplayList::fill_rect_into(out, {left ? px : px - 1.0f, py - 1.0f, 1.0f, 1.0f}, Color::rgba(0, 0, 0, 153), 0.0f, op);
            DisplayList::fill_rect_into(out, {left ? px - 1.0f : px, py - 1.0f, 1.0f, 1.0f}, Color::rgba(255, 255, 255, 153), 0.0f, op);
        }
    }
    DisplayList::pop_clip_into(out);
}

void paint_box_scrollbars(const LayoutBox& box, std::vector<DrawCmd>& out, float op) {
    const auto& st = *box.style;
    if (st.resize != ComputedStyle::Resize::None) paint_resize_grip(box, out, op);
    if (!st.visible || op <= 0.001f || st.scrollbar_width == ScrollbarWidth::None || st.scrollbar_hidden) return;
    if (!box.node || !box.node->is_element()) return;
    const std::string& tag = box.node->tag;
    if (box.node->is_root_or_body() || tag == "input" || tag == "select") return;
    const Rect bb = box.border_box;
    const float pb_x = bb.x + st.border_left;
    const float pb_y = bb.y + st.border_top;
    const float client_w = std::max(0.0f, bb.w - st.border_left - st.border_right);
    const float client_h = std::max(0.0f, bb.h - st.border_top - st.border_bottom);
    if (client_w < 20.0f || client_h < 20.0f) return;

    const bool ov_v = (box.scroll_h > client_h + 0.5f);
    const bool ov_h = (box.scroll_w > client_w + 0.5f);
    const bool show_v = (st.overflow_y == Overflow::Scroll) || (st.overflow_y == Overflow::Auto && ov_v);
    const bool show_h = (st.overflow_x == Overflow::Scroll) || (st.overflow_x == Overflow::Auto && ov_h);
    if (!show_v && !show_h) return;

    constexpr float kBar = 6.0f;
    constexpr float kPad = 2.0f;
    const Color track_col = st.scrollbar_colors ? Color(st.scrollbar_colors->track) : Color::rgba(15, 23, 42, 24);
    const Color thumb_col = st.scrollbar_colors ? Color(st.scrollbar_colors->thumb) : Color::rgba(71, 85, 105, 136);

    if (show_v) {
        const float track_h = std::max(8.0f, client_h - kPad * 2.0f - (show_h ? (kBar + kPad) : 0.0f));
        const float tx = pb_x + client_w - kBar - kPad;
        const float ty = pb_y + kPad;
        DisplayList::fill_rect_into(out, {tx, ty, kBar, track_h}, track_col, kBar * 0.5f, op);
        if (ov_v && box.scroll_h > 0.0f) {
            const float thumb_h = std::clamp(track_h * (client_h / box.scroll_h), std::min(16.0f, track_h), track_h);
            const float max_sy = std::max(1.0f, box.scroll_h - client_h);
            const float frac = std::clamp(box.scroll_top / max_sy + (box.scrolls_back_y() ? 1.0f : 0.0f), 0.0f, 1.0f);
            const float thumb_y = ty + (track_h - thumb_h) * frac;
            DisplayList::fill_rect_into(out, {tx, thumb_y, kBar, thumb_h}, thumb_col, kBar * 0.5f, op);
        }
    }
    if (show_h) {
        const float track_w = std::max(8.0f, client_w - kPad * 2.0f - (show_v ? (kBar + kPad) : 0.0f));
        const float tx = pb_x + kPad;
        const float ty = pb_y + client_h - kBar - kPad;
        DisplayList::fill_rect_into(out, {tx, ty, track_w, kBar}, track_col, kBar * 0.5f, op);
        if (ov_h && box.scroll_w > 0.0f) {
            const float thumb_w = std::clamp(track_w * (client_w / box.scroll_w), std::min(16.0f, track_w), track_w);
            const float max_sx = std::max(1.0f, box.scroll_w - client_w);
            const float frac = std::clamp(box.scroll_left / max_sx + (box.scrolls_back_x() ? 1.0f : 0.0f), 0.0f, 1.0f);
            const float thumb_x = tx + (track_w - thumb_w) * frac;
            DisplayList::fill_rect_into(out, {thumb_x, ty, thumb_w, kBar}, thumb_col, kBar * 0.5f, op);
        }
    }
}

// The gradient as an image, for areas with many repetitions; the same one as long as something shows it.
std::shared_ptr<Image> gradient_tile(const DrawCmd& cmd, int w, int h) {
#ifndef BRWSR_KRNL
    static std::mutex mu;
    std::lock_guard<std::mutex> lk(mu);
#endif
    static std::unordered_map<uint64_t, std::shared_ptr<Image>> tiles;
    static size_t bytes = 0;
    constexpr size_t kKeep = 64u << 20;
    DrawCmd sized = cmd;
    sized.rect = {0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h)};
    const uint64_t key = hash_draw_cmd(14695981039346656037ULL, sized);
    if (const auto it = tiles.find(key); it != tiles.end()) return it->second;
    for (auto it = tiles.begin(); bytes > kKeep && it != tiles.end();) {
        const bool unused = it->second.use_count() == 1;
        if (unused) bytes -= it->second->rgba.size();
        it = unused ? tiles.erase(it) : std::next(it);
    }
    const auto image = tiles.emplace(key, rasterize_gradient(sized, w, h)).first->second;
    bytes += image->rgba.size();
    return image;
}

// The edge of a box that a layer is clipped to or positioned in.
Rect fill_box_rect(const LayoutBox& box, FillBox which) {
    const auto& st = *box.style;
    Rect r = box.border_box;
    if (which == FillBox::Content) return box.content_box;
    if (which == FillBox::Padding)
        r = {r.x + st.border_left, r.y + st.border_top, std::max(0.0f, r.w - st.border_left - st.border_right),
             std::max(0.0f, r.h - st.border_top - st.border_bottom)};
    return r;
}

struct FillArea {
    Rect border, padding, content;
    float font_size = 16.0f, zoom = 1.0f;
    float px_w = 1.0f, px_h = 1.0f; // pixels for its units, where SVG files need more of them
    CornerRadii radii; // of the border box
    const LayoutBox* sliced = nullptr; // a part of a box
    Rect scrolled; // all that scrolls in it, for background-attachment: local
    Rect view;     // the viewport around an element of an <svg>, else empty

    explicit FillArea(const LayoutBox& box)
        : border(box.border_box), padding(fill_box_rect(box, FillBox::Padding)), content(box.content_box), font_size(box.style->font_size), zoom(box.style->zoom),
          radii(box.style->resolve_border_radii(border.w, border.h)), sliced(box.slice ? &box : nullptr) {
        const Rect range = box.scroll_range();
        if (range.w > 0.0f || range.h > 0.0f) scrolled = {padding.x + range.x - box.scroll_left, padding.y + range.y - box.scroll_top, padding.w + range.w, padding.h + range.h};
    }
    FillArea(const Rect& r, const CornerRadii& corners) : border(r), padding(r), content(r), radii(corners) {}

    const Rect& rect(FillBox which) const { return which == FillBox::Padding ? padding : which == FillBox::Content ? content : which == FillBox::View ? view : border; }
    // CSS Masking 1, 4: the boxes that only elements of an <svg> have
    FillBox used(FillBox which) const {
        return which == FillBox::Fill ? FillBox::Content : which == FillBox::Stroke || (which == FillBox::View && view.empty()) ? FillBox::Border : which;
    }
    // CSS Fragmentation 3 6.2: images have their place in all parts together
    Rect origin(FillBox which) const {
        Rect r = rect(which);
        if (!sliced) return r;
        const BoxSlice& s = *sliced->slice;
        const float start = which == FillBox::Border ? 0.0f : s.border_start + (which == FillBox::Content ? s.pad_start : 0.0f);
        const float end = which == FillBox::Border ? 0.0f : s.border_end + (which == FillBox::Content ? s.pad_end : 0.0f);
        (s.vertical ? r.y : r.x) = (s.vertical ? border.y : border.x) - s.before + start;
        (s.vertical ? r.h : r.w) = std::max(0.0f, s.total - start - end);
        return r;
    }
    // Corners of an inner box are rounder by its distance to the border box
    CornerRadii corners(FillBox which) const {
        const Rect& r = rect(which);
        const float l = r.x - border.x, t = r.y - border.y, right = border.w - r.w - l, bottom = border.h - r.h - t;
        return radii.grown(-t, -right, -bottom, -l);
    }
};

// Paints one layer with its size, position and repetition (CSS Backgrounds 3 §3); `loaded` is its image. Without
// `clip_all` its background-clip is the limit.
void paint_fill_layer(std::vector<DrawCmd>& out, const FillArea& box, const FillStyle& fs, size_t i, const std::shared_ptr<Image>& loaded,
                      float op, FillBox default_origin, const Rect* clip_all = nullptr) {
    const FillImage& fi = fs.images[i];
    const bool local = FillStyle::at(fs.attachments, i, FillAttachment::Scroll) == FillAttachment::Local && !clip_all && !box.scrolled.empty();
    const Rect area = local ? box.scrolled : box.origin(box.used(FillStyle::at(fs.origins, i, default_origin)));
    const FillBox clip_set = box.used(FillStyle::at(fs.clips, i, FillBox::Border));
    const FillBox clip_to = local && clip_set == FillBox::Border ? FillBox::Padding : clip_set;
    const Rect clip = clip_all ? *clip_all : box.rect(clip_to);
    const bool gradient = !fi.gradient.stops.empty();
    if (clip.empty() || (!gradient && (!loaded || !loaded->has_content()))) return;

    // A gradient has neither size nor ratio, an SVG may lack them; the area is in place of a missing size
    const NaturalSize natural = gradient ? NaturalSize{false, false, false} : loaded->natural;
    const float nw = natural.w || natural.ratio ? static_cast<float>(loaded->width) * box.zoom : area.w;
    const float nh = natural.h || natural.ratio ? static_cast<float>(loaded->height) * box.zoom : area.h;
    const FillSize size = FillStyle::at(fs.sizes, i, FillSize{});
    auto length = [&](const Length& l, float ref) { return std::max(0.0f, l.resolve(ref, box.font_size, 16.0f, area.w, area.h)); };
    const bool has_w = size.kind == BgSize::Explicit && !size.w.is_auto(), has_h = size.kind == BgSize::Explicit && !size.h.is_auto();
    float w = area.w, h = area.h;
    if (has_w) w = length(size.w, area.w);
    if (has_h) h = length(size.h, area.h);
    if (!natural.ratio) {
        if (!has_w && size.kind != BgSize::Cover && size.kind != BgSize::Contain) w = nw;
        if (!has_h && size.kind != BgSize::Cover && size.kind != BgSize::Contain) h = nh;
    } else {
        const float sx = area.w / nw, sy = area.h / nh;
        if (has_w && !has_h) h = w * nh / nw;
        else if (has_h && !has_w) w = h * nw / nh;
        else if (!has_w) {
            const float k = size.kind == BgSize::Cover ? std::max(sx, sy)
                          : size.kind == BgSize::Contain || natural.ratio_only() ? std::min(sx, sy) : 1.0f;
            w = nw * k;
            h = nh * k;
        }
    }
    auto [rx, ry] = FillStyle::at(fs.repeats, i, std::pair{FillRepeat::Repeat, FillRepeat::Repeat});
    auto rounded = [](float room, float tile) { return room / std::max(1.0f, std::round(room / tile)); };
    if (!(w > 0.0f) || !(h > 0.0f)) return;
    if (rx == FillRepeat::Round) {
        const float to = rounded(area.w, w);
        if (!has_h && ry != FillRepeat::Round && natural.ratio) h *= to / w;
        w = to;
    }
    if (ry == FillRepeat::Round) {
        const float to = rounded(area.h, h);
        if (!has_w && rx != FillRepeat::Round && natural.ratio) w *= to / h;
        h = to;
    }
    if (!(w >= 0.01f) || !(h >= 0.01f)) return;
    const Length px = FillStyle::at(fs.pos_x, i, Length::pct(0.0f)), py = FillStyle::at(fs.pos_y, i, Length::pct(0.0f));
    float x = area.x + px.resolve(area.w - w, box.font_size, 16.0f, area.w, area.h);
    float y = area.y + py.resolve(area.h - h, box.font_size, 16.0f, area.w, area.h);
    // Distance between two repetitions, 0 without repetition
    auto spacing = [](FillRepeat rep, float room, float tile, float& at, float origin) {
        if (rep == FillRepeat::NoRepeat) return 0.0f;
        if (rep != FillRepeat::Space) return tile;
        const float n = std::floor(room / tile + 1e-3f);
        if (n < 2.0f) return 0.0f;
        at = origin;
        return tile + (room - n * tile) / (n - 1.0f);
    };
    float dx = spacing(rx, area.w, w, x, area.x), dy = spacing(ry, area.h, h, y, area.y);
    if (dx > 0.0f) x -= std::ceil((x - clip.x) / dx) * dx;
    if (dy > 0.0f) y -= std::ceil((y - clip.y) / dy) * dy;
    const float nx = dx > 0.0f ? std::ceil((clip.x + clip.w - x) / dx - 1e-3f) : 1.0f;
    const float ny = dy > 0.0f ? std::ceil((clip.y + clip.h - y) / dy - 1e-3f) : 1.0f;
    if (nx < 1.0f || ny < 1.0f) return;
    if (nx < 2.0f) dx = 0.0f;
    if (ny < 2.0f) dy = 0.0f;

    DrawCmd cmd;
    cmd.op = DrawOp::Image;
    cmd.opacity = op;
    constexpr float kMaxSingle = 64.0f; // more repetitions of a gradient are drawn from an image
    if (gradient) {
        cmd.op = DrawOp::Gradient;
        cmd.gradient = build_gpu_gradient_params(fi.gradient, w, h, {}, op);
        if (nx * ny > kMaxSingle || cmd.gradient->stops.size() > static_cast<size_t>(kMaxGpuGradientStops)) {
            DrawCmd full = cmd;
            full.opacity = 1.0f;
            full.gradient = build_gpu_gradient_params(fi.gradient, w, h, {}, 1.0f);
            cmd.image = gradient_tile(full, static_cast<int>(std::ceil(w)), static_cast<int>(std::ceil(h)));
            cmd.gradient.reset();
            cmd.op = DrawOp::Image;
        }
    } else {
        cmd.image = svg_at_size(loaded, w * box.px_w, h * box.px_h);
    }
    const CornerRadii corners = clip_all ? CornerRadii{} : box.corners(clip_to);
    // A single one of just this size has the corners itself
    if (dx == 0.0f && dy == 0.0f && std::fabs(x - clip.x) + std::fabs(y - clip.y) + std::fabs(w - clip.w) + std::fabs(h - clip.h) < 0.01f) {
        cmd.rect = clip;
        cmd.radii = corners;
        if (cmd.gradient) cmd.gradient = build_gpu_gradient_params(fi.gradient, clip.w, clip.h, corners, op);
        out.push_back(std::move(cmd));
        return;
    }
    DisplayList::push_clip_into(out, clip, corners);
    const bool gaps = (dx > 0.0f && dx != w) || (dy > 0.0f && dy != h);
    if (cmd.op == DrawOp::Image && !gaps && (dx > 0.0f || dy > 0.0f)) {
        cmd.tile = {x, y, w, h};
        cmd.repeat_x = dx > 0.0f;
        cmd.repeat_y = dy > 0.0f;
        cmd.rect = {cmd.repeat_x ? clip.x : x, cmd.repeat_y ? clip.y : y, cmd.repeat_x ? clip.w : w, cmd.repeat_y ? clip.h : h};
        out.push_back(std::move(cmd));
    } else {
        for (float row = 0.0f; row < ny; row += 1.0f) {
            for (float col = 0.0f; col < nx; col += 1.0f) {
                cmd.rect = {x + col * dx, y + row * dy, w, h};
                out.push_back(cmd);
            }
        }
    }
    DisplayList::pop_clip_into(out);
}

void open_composite(std::vector<DrawCmd>& out, LayerComposite how, bool luminance = false) {
    auto lp = std::make_shared<LayerParams>();
    lp->composite = how;
    lp->luminance = luminance;
    out.push_back(DisplayList::push_layer_cmd(std::move(lp)));
}

void paint_mask_picture(std::vector<DrawCmd>& out, const std::shared_ptr<Image>& image, const Rect& at) {
    DrawCmd cmd;
    cmd.op = DrawOp::Image;
    cmd.rect = at;
    cmd.image = image;
    out.push_back(std::move(cmd));
}

// Paints the layers of a mask, each by paint(number, whether it is a <mask>), and combines them. Those of skip(number) are not there
template <class Paint, class Skip>
void paint_mask_layers(const FillStyle& m, std::vector<DrawCmd>& out, Paint&& paint, Skip&& skip) {
    bool below = false;
    for (size_t i = m.images.size(); i-- > 0;) {
        if (skip(i)) continue;
        // The operator of a layer combines it with those below; there are none below the last one
        const MaskComposite op = below ? FillStyle::at(m.composites, i, MaskComposite::Add) : MaskComposite::Add;
        below = true;
        const bool element = !m.images[i].element.empty(); // has its mode already
        const bool luminance = !element && FillStyle::at(m.modes, i, MaskMode::MatchSource) == MaskMode::Luminance;
        const bool own_layer = op != MaskComposite::Add || luminance;
        if (own_layer)
            open_composite(out, op == MaskComposite::Subtract ? LayerComposite::SrcOut : op == MaskComposite::Intersect ? LayerComposite::DstIn
                 : op == MaskComposite::Exclude ? LayerComposite::Xor : LayerComposite::SrcOver, luminance);
        paint(i, element);
        if (own_layer) DisplayList::pop_layer_into(out);
    }
}

// Paints the mask of a box as a layer that keeps only the part of its group where the mask is.
void paint_mask(const LayoutBox& box, std::vector<DrawCmd>& out) {
    const FillStyle& m = *box.style->mask;
    const FillArea area(box);
    open_composite(out, LayerComposite::DstIn);
    paint_mask_layers(m, out, [&](size_t i, bool element) {
        const std::shared_ptr<Image> image = i < box.mask_images.size() ? box.mask_images[i] : nullptr;
        if (!element) {
            const Rect all = FillStyle::at(m.clips, i, FillBox::Border) == FillBox::None ? compute_subtree_bounds(box, false) : Rect{};
            paint_fill_layer(out, area, m, i, image, 1.0f, FillBox::Border, all.empty() ? nullptr : &all);
        } else if (image && i < box.mask_areas.size()) {
            const Rect& at = box.mask_areas[i];
            paint_mask_picture(out, image, {at.x + box.border_box.x, at.y + box.border_box.y, at.w, at.h});
        }
    }, [](size_t) { return false; });
    DisplayList::pop_layer_into(out);
}

void paint_clip_mask(const LayoutBox& box, std::vector<DrawCmd>& out) {
    open_composite(out, LayerComposite::DstIn);
    if (box.clip_mask->image) {
        DrawCmd cmd;
        cmd.op = DrawOp::Image;
        cmd.rect = box.clip_mask->at;
        cmd.rect.x += box.border_box.x;
        cmd.rect.y += box.border_box.y;
        cmd.image = box.clip_mask->image;
        out.push_back(std::move(cmd));
    }
    DisplayList::pop_layer_into(out);
}

// The box whose background is that of the canvas (CSS Backgrounds 3 §2.11), while a list is built
thread_local const LayoutBox* canvas_background = nullptr;
// CSS View Transitions 1, 7.7: the box that a picture is made of. Its transform, its blending and its backdrop are those of the ::view-transition-group()
thread_local const LayoutBox* picture_of = nullptr;
thread_local std::vector<const Node*>* named_boxes = nullptr; // of named_in_paint_order()
bool has_own_picture(const LayoutBox& box) { return box.node && box.node->in_transition && !box.generated && &box != picture_of; }

void open_layer(std::vector<DrawCmd>& out, BlendMode blend, float opacity = 1.0f) {
    auto lp = std::make_shared<LayerParams>();
    lp->blend = blend;
    lp->opacity = opacity;
    out.push_back(DisplayList::push_layer_cmd(std::move(lp)));
}

// Blend modes see what is below them in the same background only (Compositing 1, 6)
bool blends_layers(const FillStyleRef& bg) {
    return bg && std::any_of(bg->blends.begin(), bg->blends.end(), [](BlendMode m) { return m != BlendMode::Normal; });
}

void paint_fill_layers(std::vector<DrawCmd>& out, const FillArea& area, const FillStyleRef& bg, const std::vector<std::shared_ptr<Image>>& images,
                       float op, const Rect* clip_all = nullptr) {
    if (!bg || area.border.empty()) return;
    for (size_t i = bg->images.size(); i-- > 0;) {
        const BlendMode blend = FillStyle::at(bg->blends, i, BlendMode::Normal);
        if (blend != BlendMode::Normal) open_layer(out, blend);
        paint_fill_layer(out, area, *bg, i, i < images.size() ? images[i] : nullptr, op, FillBox::Padding, clip_all);
        if (blend != BlendMode::Normal) DisplayList::pop_layer_into(out);
    }
}

DrawCmd text_cmd(const InlineRun& run) {
    DrawCmd cmd;
    cmd.op = DrawOp::Text;
    cmd.rect = {run.rect.x + run.pad_x, run.rect.y + run.pad_y, run.rect.w - run.pad_x * 2.0f, run.rect.h - run.pad_y * 2.0f};
    cmd.text = run.text;
    cmd.color = run.ink ? run.ink->fill.value_or(run.color) : run.color;
    cmd.font_size = run.font_size;
    cmd.font_weight = run.font_weight;
    cmd.font_italic = run.font_italic;
    cmd.font_family = run.font_family;
    cmd.font_families = run.font_families;
    cmd.flow = run.flow;
    cmd.letter_spacing = run.letter_spacing;
    cmd.word_spacing = run.word_spacing;
    cmd.lines = run.lines;
    return cmd;
}

// The shadows of `n` runs with the same ink, which are below all of their text
void paint_text_shadows(const InlineRun* runs, size_t n, std::vector<DrawCmd>& out, float op) {
    const auto& shadows = runs[0].ink->shadows;
    for (auto sh = shadows.rbegin(); sh != shadows.rend(); ++sh) {
        if (sh->blur > 0.0f) {
            auto layer = std::make_shared<LayerParams>();
            layer->opacity = op;
            FilterOp blur;
            blur.kind = FilterOp::Kind::Blur;
            blur.amount = sh->blur * 0.5f;
            layer->filters.push_back(blur);
            out.push_back(DisplayList::push_layer_cmd(std::move(layer)));
        }
        for (size_t i = 0; i < n; ++i) {
            DrawCmd cmd = text_cmd(runs[i]);
            cmd.rect.x += sh->x;
            cmd.rect.y += sh->y;
            cmd.color = cmd.lines.under_color = cmd.lines.through_color = cmd.lines.over_color = sh->color.value_or(runs[i].color);
            if (sh->blur <= 0.0f) cmd.opacity = op;
            out.push_back(std::move(cmd));
        }
        if (sh->blur > 0.0f) DisplayList::pop_layer_into(out);
    }
}

// All text in a box, opaque, as the shape of background-clip: text
void paint_text_shape(const LayoutBox& box, std::vector<DrawCmd>& out) {
    for (const InlineRun& run : box.inline_runs) {
        if (!run.visible || run.opacity <= 0.0f) continue;
        out.push_back(text_cmd(run));
        out.back().color = Color::rgb(0, 0, 0);
    }
    for (const auto& ch : box.children) if (ch->style->visible) paint_text_shape(*ch, out);
}

// What `fill` paints, but only where `shape` does
template <class Fill, class Shape>
void paint_clipped(std::vector<DrawCmd>& out, Fill fill, Shape shape) {
    auto layer = [&](LayerComposite how) {
        auto lp = std::make_shared<LayerParams>();
        lp->composite = how;
        out.push_back(DisplayList::push_layer_cmd(std::move(lp)));
    };
    layer(LayerComposite::SrcOver);
    fill();
    layer(LayerComposite::DstIn);
    shape();
    DisplayList::pop_layer_into(out);
    DisplayList::pop_layer_into(out);
}

// Where a picture of w x h lies in its box, empty if it fills it (CSS Images 3, 5.5)
Rect fit_object(const ComputedStyle& st, const Rect& box, float w, float h, NaturalSize natural) {
    if (st.object_fit == ObjectFit::Fill || !natural.ratio || box.empty() || !(w > 0.0f) || !(h > 0.0f)) return {};
    const float inside = std::min(box.w / w, box.h / h);
    float k = 1.0f;
    if (st.object_fit == ObjectFit::Cover) k = std::max(box.w / w, box.h / h);
    else if (st.object_fit == ObjectFit::Contain || natural.ratio_only()) k = inside;
    else if (st.object_fit == ObjectFit::ScaleDown) k = std::min(1.0f, inside);
    w *= k;
    h *= k;
    return {box.x + st.object_x.resolve(box.w - w, st.font_size, 16.0f, box.w, box.h), box.y + st.object_y.resolve(box.h - h, st.font_size, 16.0f, box.w, box.h), w, h};
}

// The dark edge of a border with relief, and a lighter one where that would not be seen beside it
Color shade(Color c, bool dark) {
    const float most = static_cast<float>(std::max({c.r, c.g, c.b})) / 255.0f;
    const auto scaled = [&](float k) {
        const auto part = [&](uint8_t v) { return static_cast<uint8_t>(std::min(255.0f, static_cast<float>(v) / 255.0f * k * 255.99998f)); };
        return Color::rgba(part(c.r), part(c.g), part(c.b), c.a);
    };
    const Color darker = most > 0.0f ? scaled(std::max(0.0f, most - 0.33f) / most) : c;
    if (dark) return darker;
    const auto luminance = [](Color v) {
        const auto lin = [](uint8_t x) { const float f = static_cast<float>(x) / 255.0f; return f <= 0.04045f ? f / 12.92f : std::pow((f + 0.055f) / 1.055f, 2.4f); };
        return 0.2126f * lin(v.r) + 0.7152f * lin(v.g) + 0.0722f * lin(v.b);
    };
    if ((luminance(c) + 0.05f) / (luminance(darker) + 0.05f) >= 1.75f) return c;
    return most > 0.0f ? scaled(std::min(1.0f, most + 0.33f) / most) : Color::rgba(84, 84, 84, c.a);
}

// CSS Backgrounds 3, 4.2: a border as rings of plain, dashed and dotted lines. Each ring has the widths of all sides, so that the
// corners are right, and only the colors of its own. `all` has the widths and the colors
void add_border_layers(const DrawCmd& all, const std::array<BorderStyle, 4>& styles, std::vector<DrawCmd>& out) {
    const float widths[4] = {all.bt, all.br, all.bb, all.bl};
    const Color colors[4] = {all.ct, all.cr, all.cb, all.cl};
    enum Ring : uint8_t { Plain, Dashes, Dots, OuterHalf, InnerHalf, OuterThird, InnerThird, kRings };
    for (uint8_t ring = Plain; ring < kRings; ++ring) {
        Color c[4];
        bool any = false;
        for (size_t i = 0; i < 4; ++i) {
            BorderStyle s = styles[i];
            const float w = widths[i];
            if (w <= 0.0f || s <= BorderStyle::Hidden || colors[i].transparent()) continue;
            if ((s == BorderStyle::Double && w < 3.0f) || ((s == BorderStyle::Groove || s == BorderStyle::Ridge) && w < 2.0f)) s = BorderStyle::Solid;
            const bool begin = i == 0 || i == 3; // lit from the top left
            switch (s) {
            case BorderStyle::Dashed: if (ring != Dashes) continue; c[i] = colors[i]; break;
            case BorderStyle::Dotted: if (ring != Dots) continue; c[i] = colors[i]; break;
            case BorderStyle::Double: if (ring != OuterThird && ring != InnerThird) continue; c[i] = colors[i]; break;
            case BorderStyle::Groove:
            case BorderStyle::Ridge:
                if (ring != OuterHalf && ring != InnerHalf) continue;
                c[i] = shade(colors[i], (begin == (s == BorderStyle::Groove)) == (ring == OuterHalf));
                break;
            case BorderStyle::Inset:
            case BorderStyle::Outset: if (ring != Plain) continue; c[i] = shade(colors[i], begin == (s == BorderStyle::Inset)); break;
            default: if (ring != Plain) continue; c[i] = colors[i]; break;
            }
            any = true;
        }
        if (!any) continue;
        float from[4]{}, w[4];
        for (size_t i = 0; i < 4; ++i) {
            w[i] = widths[i];
            const float half = std::ceil(w[i] * 0.5f), third = std::floor((w[i] + 1.0f) / 3.0f);
            if (ring == OuterHalf) w[i] = half;
            else if (ring == OuterThird) w[i] = third;
            else if (ring == InnerHalf) { from[i] = half; w[i] -= half; }
            else if (ring == InnerThird) { from[i] = w[i] - third; w[i] = third; }
        }
        DrawCmd cmd = all;
        cmd.border_style = ring == Dashes ? BorderStyle::Dashed : ring == Dots ? BorderStyle::Dotted : BorderStyle::Solid;
        cmd.rect = {all.rect.x + from[3], all.rect.y + from[0], all.rect.w - from[1] - from[3], all.rect.h - from[0] - from[2]};
        if (cmd.rect.w <= 0.0f || cmd.rect.h <= 0.0f) continue;
        cmd.radii = all.radii.grown(-from[0], -from[1], -from[2], -from[3]);
        cmd.bt = w[0]; cmd.br = w[1]; cmd.bb = w[2]; cmd.bl = w[3];
        cmd.ct = c[0]; cmd.cr = c[1]; cmd.cb = c[2]; cmd.cl = c[3];
        out.push_back(std::move(cmd));
    }
}

// Paints the border-image in place of the styles of the border; false without a picture (CSS Backgrounds 3, 6)
bool paint_border_image(const LayoutBox& box, const Rect& bb, float op, std::vector<DrawCmd>& out) {
    const ComputedStyle& st = *box.style;
    if (!st.border_image) return false;
    const BorderImage& b = *st.border_image.p;
    const bool gradient = b.source.url.empty();
    if (!gradient && !box.border_image) return false;
    const float lines[4] = {st.border_top, st.border_right, st.border_bottom, st.border_left};
    const auto size = [&](const Length& l, float ref, float unit) {
        return std::max(0.0f, l.unit == Length::Unit::Fr ? l.value * unit : l.resolve(ref, st.font_size, 16.0f, ref, ref));
    };
    float o[4], w[4], s[4];
    for (size_t i = 0; i < 4; ++i) o[i] = size(b.outset[i], 0.0f, lines[i]);
    const Rect area{bb.x - o[3], bb.y - o[0], bb.w + o[1] + o[3], bb.h + o[0] + o[2]};
    if (area.w < 0.5f || area.h < 0.5f) return true;

    std::shared_ptr<Image> image;
    float iw = area.w, ih = area.h;
    if (gradient) {
        DrawCmd full;
        full.op = DrawOp::Gradient;
        full.gradient = build_gpu_gradient_params(b.source.gradient, iw, ih, {}, 1.0f);
        image = gradient_tile(full, static_cast<int>(std::ceil(iw)), static_cast<int>(std::ceil(ih)));
    } else {
        const NaturalSize& natural = box.border_image->natural;
        if (natural.w || natural.ratio) iw = static_cast<float>(box.border_image->width) * st.zoom;
        if (natural.h || natural.ratio) ih = static_cast<float>(box.border_image->height) * st.zoom;
        image = svg_at_size(box.border_image, iw, ih);
    }
    if (!image || iw <= 0.0f || ih <= 0.0f) return false;
    for (size_t i = 0; i < 4; ++i) {
        const float ref = i % 2 ? iw : ih;
        s[i] = std::min(ref, size(b.slice[i], ref, 1.0f));
        w[i] = b.width[i].is_auto() ? s[i] : size(b.width[i], i % 2 ? area.w : area.h, lines[i]);
    }
    float fit = 1.0f;
    if (w[1] + w[3] > area.w) fit = area.w / (w[1] + w[3]);
    if (w[0] + w[2] > area.h) fit = std::min(fit, area.h / (w[0] + w[2]));
    for (float& v : w) v *= fit;

    // `part` of the picture shown in `at`
    const auto show = [&](const Rect& part, const Rect& at) {
        DrawCmd cmd;
        cmd.op = DrawOp::Image;
        cmd.opacity = op;
        cmd.image = image;
        cmd.rect = at;
        const float kx = at.w / part.w, ky = at.h / part.h;
        cmd.object = {at.x - part.x * kx, at.y - part.y * ky, iw * kx, ih * ky};
        out.push_back(std::move(cmd));
    };
    // Size, distance and offset of the repetitions in `room`
    struct Run { float size, step, at; int n; };
    const auto run = [](EdgeRepeat how, float room, float tile) -> Run {
        tile = std::max(tile, 1.0f);
        const int most = static_cast<int>(std::min(room / tile + 1e-3f, 1e6f));
        if (how == EdgeRepeat::Stretch || (how == EdgeRepeat::Space && most < 1)) return {room, room, 0.0f, how == EdgeRepeat::Stretch ? 1 : 0};
        if (how == EdgeRepeat::Round) {
            const int n = std::max(1, static_cast<int>(std::round(std::min(room / tile, 1e6f))));
            return {room / static_cast<float>(n), room / static_cast<float>(n), 0.0f, n};
        }
        if (how == EdgeRepeat::Space) {
            const float gap = (room - static_cast<float>(most) * tile) / static_cast<float>(most + 1);
            return {tile, tile + gap, gap, most};
        }
        // One is in the middle
        const int beside = static_cast<int>(std::ceil(std::max(0.0f, (room - tile) * 0.5f) / tile - 1e-3f));
        return {tile, tile, (room - tile) * 0.5f - static_cast<float>(beside) * tile, 2 * beside + 1};
    };
    const auto tiled = [&](const Rect& part, const Rect& at, EdgeRepeat rx, EdgeRepeat ry, float kx, float ky) {
        if (part.w <= 0.0f || part.h <= 0.0f || at.w <= 0.0f || at.h <= 0.0f) return;
        const Run x = run(rx, at.w, part.w * kx), y = run(ry, at.h, part.h * ky);
        const bool clip = (x.n > 1 || y.n > 1 || x.at < 0.0f || y.at < 0.0f);
        if (clip) DisplayList::push_clip_into(out, at, CornerRadii::zero());
        for (int j = 0; j < y.n; ++j)
            for (int i = 0; i < x.n; ++i)
                show(part, {at.x + x.at + static_cast<float>(i) * x.step, at.y + y.at + static_cast<float>(j) * y.step, x.size, y.size});
        if (clip) DisplayList::pop_clip_into(out);
    };
    const auto scale = [](float to, float from) { return to > 0.0f && from > 0.0f ? to / from : 0.0f; };
    const float px[3] = {0.0f, s[3], iw - s[1]}, pw[3] = {s[3], iw - s[1] - s[3], s[1]};
    const float py[3] = {0.0f, s[0], ih - s[2]}, ph[3] = {s[0], ih - s[0] - s[2], s[2]};
    const float ax[3] = {area.x, area.x + w[3], area.x + area.w - w[1]}, aw[3] = {w[3], area.w - w[1] - w[3], w[1]};
    const float ay[3] = {area.y, area.y + w[0], area.y + area.h - w[2]}, ah[3] = {w[0], area.h - w[0] - w[2], w[2]};
    const float top = scale(w[0], s[0]), bottom = scale(w[2], s[2]), left = scale(w[3], s[3]), right = scale(w[1], s[1]);
    for (size_t j = 0; j < 3; ++j) {
        for (size_t i = 0; i < 3; ++i) {
            const bool middle_x = i == 1, middle_y = j == 1;
            if (middle_x && middle_y && !b.fill) continue;
            // The middle follows the scale of the edges above and left of it
            const float kx = j == 0 ? top : j == 2 ? bottom : top > 0.0f ? top : bottom > 0.0f ? bottom : 1.0f;
            const float ky = i == 0 ? left : i == 2 ? right : left > 0.0f ? left : right > 0.0f ? right : 1.0f;
            tiled({px[i], py[j], pw[i], ph[j]}, {ax[i], ay[j], aw[i], ah[j]}, middle_x ? b.repeat_x : EdgeRepeat::Stretch,
                  middle_y ? b.repeat_y : EdgeRepeat::Stretch, kx, ky);
        }
    }
    return true;
}

void add_borders(const LayoutBox& box, const Rect& bb, const CornerRadii& radii, float op, bool lines, std::vector<DrawCmd>& out) {
    const ComputedStyle& st = *box.style;
    DrawCmd cmd;
    cmd.op = DrawOp::BorderRect;
    cmd.rect = bb;
    cmd.radii = radii;
    cmd.opacity = op;
    cmd.bt = st.border_top; cmd.br = st.border_right; cmd.bb = st.border_bottom; cmd.bl = st.border_left;
    cmd.ct = st.border_top_color; cmd.cr = st.border_right_color; cmd.cb = st.border_bottom_color; cmd.cl = st.border_left_color;
    if (st.native_frame && st.border_top_style == BorderStyle::Inset && lines) { // <hr> and <iframe>
        cmd.ct = cmd.cl = Color::rgb(154, 154, 154);
        cmd.cb = cmd.cr = Color::rgb(238, 238, 238);
        add_border_layers(cmd, {BorderStyle::Solid, BorderStyle::Solid, BorderStyle::Solid, BorderStyle::Solid}, out);
        return;
    }
    if (st.native_frame && !lines) { // controls: one thin line, whatever width the layout has for it
        cmd.bt = cmd.br = cmd.bb = cmd.bl = std::min(1.0f, st.border_top);
        cmd.ct = cmd.cr = cmd.cb = cmd.cl = frame_colors(*box.node, st).line;
        add_border_layers(cmd, {BorderStyle::Solid, BorderStyle::Solid, BorderStyle::Solid, BorderStyle::Solid}, out);
        return;
    }
    add_border_layers(cmd, {st.border_top_style, st.border_right_style, st.border_bottom_style, st.border_left_style}, out);
}

// The window of a frame: the commands that its own document has painted
void paint_frame(const LayoutBox& box, const DisplayList& shown, const CornerRadii& radii, float op, std::vector<DrawCmd>& out) {
    const Rect& cb = box.content_box;
    if (cb.w <= 0.0f || cb.h <= 0.0f || shown.cmds.empty()) return;
    DisplayList::push_clip_into(out, cb, radii);
    const float zoom = box.style->zoom;
    const float to[6] = {zoom, 0.0f, 0.0f, zoom, std::round(cb.x), std::round(cb.y)};
    DisplayList::push_transform_into(out, to, {0.0f, 0.0f, cb.w / zoom, cb.h / zoom});
    // Nothing in it blends with the page
    const DrawCmd& first = shown.cmds.front();
    const bool opaque = first.op == DrawOp::FillRect && first.color.a == 255 && first.rect.w * zoom >= cb.w && first.rect.h * zoom >= cb.h;
    const bool group = op < 1.0f || (!opaque && std::any_of(shown.cmds.begin(), shown.cmds.end(), [](const DrawCmd& c) {
        return c.op == DrawOp::Backdrop || (c.op == DrawOp::PushLayer && (c.layer->blend != BlendMode::Normal || c.layer->covers_group()));
    }));
    if (group) open_layer(out, BlendMode::Normal, op);
    out.insert(out.end(), shown.cmds.begin(), shown.cmds.end());
    if (group) DisplayList::pop_layer_into(out);
    DisplayList::pop_transform_into(out);
    DisplayList::pop_clip_into(out);
}

thread_local FontEngine* caption_fonts = nullptr;

// The cues that show now: in the middle, above the lower edge or the controls (WebVTT 7.1, where no cue asks for a place)
void paint_captions(const LayoutBox& box, std::vector<DrawCmd>& out, float op) {
    if (!caption_fonts) return;
    const Rect& area = box.content_box;
    const float size = area.h * 0.05f, line_h = size * 1.3f, room = area.w * 0.9f;
    if (size < 1.0f) return;
    const auto width = [&](std::string_view s) { return caption_fonts->measure_text(s, FontFamily::Sans, size, 400, false); };
    std::vector<std::string> lines;
    for (std::string_view left = box.node->media_ui.captions; !left.empty();) {
        std::string_view row = left.substr(0, left.find('\n'));
        left.remove_prefix(std::min(left.size(), row.size() + 1));
        std::string line;
        while (!row.empty()) {
            const std::string_view word = row.substr(0, row.find(' '));
            row.remove_prefix(std::min(row.size(), word.size() + 1));
            std::string longer = line.empty() ? std::string(word) : line + " " + std::string(word);
            if (!line.empty() && width(longer) > room) lines.push_back(std::exchange(line, std::string(word)));
            else line = std::move(longer);
        }
        if (!line.empty()) lines.push_back(std::move(line));
    }
    const float foot = box.node->has_attr("controls") ? MediaBar(box.border_box, true).bar.h : area.h * 0.05f;
    float y = area.y + area.h - foot - line_h * static_cast<float>(lines.size());
    for (std::string& line : lines) {
        const float w = width(line), x = area.x + (area.w - w) * 0.5f;
        DisplayList::fill_rect_into(out, {x - size * 0.2f, y, w + size * 0.4f, line_h}, Color::rgba(0, 0, 0, 204), 0.0f, op);
        DrawCmd text;
        text.op = DrawOp::Text;
        text.rect = {x, y, w + 1.0f, line_h};
        text.text = std::move(line);
        text.color = Color::white();
        text.font_size = size;
        text.opacity = op;
        out.push_back(std::move(text));
        y += line_h;
    }
}

void paint_transition_picture(const LayoutBox& box, std::vector<DrawCmd>& out, float op);

void paint_box_self(const LayoutBox& box, std::vector<DrawCmd>& out, float op, bool& pushed_clip, PlanePart part = PlanePart::Whole) {
    const auto& st = *box.style;
    if (op <= 0.001f) return;
    Rect bb = box.border_box;
    bb.y += box.frame_top;
    bb.h -= box.frame_top;
    Rect cb = box.content_box;

    const bool lines = box.node && (box.node->tag == "hr" || box.node->tag == "iframe");
    const bool control = st.native_frame && box.node && !lines && st.border_top > 0.0f;
    const CornerRadii radii = control ? CornerRadii::uniform(is_push_button(*box.node) ? 3.0f : 1.5f) : st.resolve_border_radii(bb.w, bb.h);

    const bool blank = st.hide_empty_cells && st.display == Display::TableCell && !st.border_collapse && box.children.empty() && box.inline_runs.empty(); // CSS 2.1 17.6.1.1
    if (st.visible && !blank && part != PlanePart::Content) {
        // 1. Outset box shadows, the first on top; nothing of them is seen through the box
        const bool covered = &box != canvas_background && st.background.a == 255 && op >= 1.0f && !st.bg;
        for (auto sh = st.shadows.rbegin(); sh != st.shadows.rend(); ++sh) {
            const Rect sr{bb.x + sh->offset_x - sh->spread, bb.y + sh->offset_y - sh->spread, bb.w + sh->spread * 2.0f, bb.h + sh->spread * 2.0f};
            if (sh->inset || sh->color.transparent() || sr.empty() || (sh->blur <= 0.0f && sr == bb && sh->spread == 0.0f)) continue;
            DrawCmd cmd;
            cmd.op = DrawOp::ShadowRect;
            cmd.rect = sr;
            cmd.color = sh->color;
            cmd.radii = radii.grown(sh->spread);
            cmd.blur = sh->blur;
            cmd.opacity = op;
            if (!covered) {
                cmd.shadow_cut = bb;
                cmd.shadow_cut_radii = radii;
            }
            out.push_back(std::move(cmd));
        }

        // 2. Background color and images
        const bool framed = !replaces_frame(box);
        if (framed && control) {
            DisplayList::fill_rect_into(out, bb, frame_colors(*box.node, st).fill, radii, op);
        } else if (framed && &box != canvas_background && (!st.background.transparent() || st.bg)) {
            const FillArea area(box);
            auto fill = [&] {
                // The color goes as far as the image below all others
                const FillBox clip = st.bg.p && !st.bg->clips.empty() ? FillStyle::at(st.bg->clips, std::max<size_t>(st.bg->images.size(), 1) - 1, FillBox::Border)
                                                                       : FillBox::Border;
                const bool group = blends_layers(st.bg);
                if (group) open_layer(out, BlendMode::Normal, op);
                const float own = group ? 1.0f : op;
                if (!st.background.transparent() && !area.rect(clip).empty())
                    DisplayList::fill_rect_into(out, area.rect(clip), st.background, area.corners(clip), own);
                paint_fill_layers(out, area, st.bg, box.bg_images, own);
                if (group) DisplayList::pop_layer_into(out);
            };
            if (st.bg.clips_to_text()) paint_clipped(out, fill, [&] { paint_text_shape(box, out); });
            else fill();
        }

        // 2b. Inset box shadows (CSS Backgrounds 3, 6.1): inside the padding box, above the background, below the borders
        for (auto sh = st.shadows.rbegin(); sh != st.shadows.rend(); ++sh) {
            const Rect pb{bb.x + st.border_left, bb.y + st.border_top, std::max(0.0f, bb.w - st.border_left - st.border_right),
                          std::max(0.0f, bb.h - st.border_top - st.border_bottom)};
            if (!sh->inset || sh->color.transparent() || pb.empty()) continue;
            DrawCmd cmd;
            cmd.op = DrawOp::ShadowRect;
            cmd.rect = pb;
            cmd.color = sh->color;
            cmd.radii = radii.grown(-st.border_top, -st.border_right, -st.border_bottom, -st.border_left);
            cmd.blur = sh->blur;
            cmd.shadow_dx = sh->offset_x;
            cmd.shadow_dy = sh->offset_y;
            cmd.shadow_spread = sh->spread;
            cmd.shadow_inset = true;
            cmd.opacity = op;
            out.push_back(std::move(cmd));
        }

        // 3. Borders
        if (!framed || paint_border_image(box, bb, op, out)) {
        } else if (st.border_top > 0 || st.border_right > 0 || st.border_bottom > 0 || st.border_left > 0) {
            std::vector<DrawCmd> borders;
            add_borders(box, bb, radii, op, lines, borders);
            if (box.frame_gap_w > 0.0f) { // left of the legend, right of it and below
                const float x0 = bb.x + box.frame_gap_x, x1 = x0 + box.frame_gap_w, y1 = bb.y + st.border_top;
                for (const Rect& part : {Rect{bb.x, bb.y, x0 - bb.x, st.border_top}, Rect{x1, bb.y, bb.x + bb.w - x1, st.border_top}, Rect{bb.x, y1, bb.w, bb.h - st.border_top}}) {
                    if (part.w <= 0.0f || part.h <= 0.0f) continue;
                    DisplayList::push_clip_into(out, part, CornerRadii::zero());
                    out.insert(out.end(), borders.begin(), borders.end());
                    DisplayList::pop_clip_into(out);
                }
            } else {
                std::move(borders.begin(), borders.end(), std::back_inserter(out));
            }
        }
    }

    if (part == PlanePart::Background) return;

    // 4. Optional clipping (clip to padding box so children never overwrite borders; preserve inner border-radius)
    Rect pb{};
    CornerRadii clip_radii{};
    pushed_clip = box_clip_rect(box, pb, clip_radii);
    if (pushed_clip) {
        DisplayList::push_clip_into(out, pb, clip_radii);
    }

    // 4b. CSS Multi-column vertical column-rule lines (inside overflow clip, below column content)
    if (st.visible && !box.column_rules.empty() && st.column_rule_style > BorderStyle::Hidden && st.column_rule_width > 0.0f) {
        const Color rc = st.column_rule_color_set ? st.column_rule_color : st.color;
        const float rw = st.column_rule_width;
        if (!rc.transparent()) {
            for (const ColumnRuleLine& rule : box.column_rules) {
                if (rule.h <= 0.0f) continue;
                const Rect rr{rule.x - rw * 0.5f, rule.y, rw, rule.h};
                DrawCmd cmd;
                cmd.op = DrawOp::BorderRect;
                cmd.rect = rr;
                cmd.opacity = op;
                cmd.bl = rw;
                cmd.cl = rc;
                const BorderStyle none = BorderStyle::None;
                add_border_layers(cmd, {none, none, none, st.column_rule_style}, out);
            }
        }
    }

    if (st.visible && box.node && box.node->tag == "iframe" && box.node->iframe_doc && box.node->iframe_doc->shown)
        paint_frame(box, *box.node->iframe_doc->shown, radii.grown(-st.border_top, -st.border_right, -st.border_bottom, -st.border_left), op, out);

    // 5. Image / inline SVG payload (including deferred below-the-fold SVGs and live canvas/video media_image)
    std::shared_ptr<Image> draw_img = box.image;
    if (box.node && box.node->is_element() &&
        (box.node->tag == "canvas" || box.node->tag == "video") &&
        box.node->media_image && box.node->media_image->has_content()) {
        draw_img = box.node->media_image;
    }
    if (const FillStyleRef* fill = box.node && box.node->shows_image && !box.generated && st.visible ? st.content_gradient() : nullptr)
        paint_fill_layers(out, FillArea(box), *fill, {}, op);
    if (st.visible && draw_img && draw_img->has_content()) {
        if (box.node && box.node->tag == "canvas" && draw_img == box.node->media_image) draw_img->published = true;
        DrawCmd cmd;
        cmd.op = DrawOp::Image;
        const bool beyond = draw_img == box.image && draw_img->svg_reach != SvgReach{};
        cmd.rect = beyond ? box.picture_rect() : cb;
        cmd.image = std::move(draw_img);
        const float density = (box.node && box.node->tag == "img" ? std::max(1e-3f, box.node->img_density) : 1.0f) / st.zoom;
        cmd.object = fit_object(st, cb, static_cast<float>(cmd.image->width) / density, static_cast<float>(cmd.image->height) / density, cmd.image->natural);
        if (const Rect& o = cmd.object.empty() ? cb : cmd.object; cmd.image->svg_doc) cmd.image = svg_at_size(cmd.image, o.w, o.h);
        if (beyond) cmd.object = cmd.rect;
        cmd.opacity = op;
        if (!(box.node && box.node->tag == "svg" && st.overflow_x == Overflow::Visible))
            cmd.radii = radii.grown(-st.border_top, -st.border_right, -st.border_bottom, -st.border_left);
        // Round corners belong to the box, not to a smaller picture in it
        const Rect& o = cmd.object;
        const bool clip = cmd.radii.any() && !o.empty() && (o.x > cb.x + 0.01f || o.y > cb.y + 0.01f || o.x + o.w < cb.x + cb.w - 0.01f || o.y + o.h < cb.y + cb.h - 0.01f);
        if (clip) {
            DisplayList::push_clip_into(out, cb, cmd.radii);
            cmd.radii = {};
        }
        out.push_back(std::move(cmd));
        if (clip) DisplayList::pop_clip_into(out);
    }

    if (st.visible && box.node && box.node->is_transition_part() && !box.generated) paint_transition_picture(box, out, op);

    // The place of a missing picture that has a size
    if (st.visible && box.node && box.node->tag == "img" && !box.node->shows_alt && !st.width.is_auto() && !st.height.is_auto() && box.node->lacks_picture() &&
        (!st.content_image() || shows_missing_icon(st)) && cb.w > 0.0f && cb.h > 0.0f) {
        const float w = std::min(1.0f, cb.w), h = std::min(1.0f, cb.h);
        for (const Rect& r : {Rect{cb.x, cb.y, cb.w, h}, Rect{cb.x, cb.y + cb.h - h, cb.w, h}, Rect{cb.x, cb.y + h, w, cb.h - 2.0f * h}, Rect{cb.x + cb.w - w, cb.y + h, w, cb.h - 2.0f * h}})
            if (r.w > 0.0f && r.h > 0.0f) DisplayList::fill_rect_into(out, r, Color::rgba(192, 192, 192, 255), 0.0f, op);
    }

    // 5b. What the system draws of a control
    if (st.visible) paint_form_control(box, out, op);

    if (st.visible && box.marks)
        for (const Rect& r : box.marks->selected) DisplayList::fill_rect_into(out, r, Color::rgba(59, 130, 246, 95), 0.0f, op);

    // 6. Inline text runs
    const auto shown = [](const InlineRun& run) { return run.visible && run.opacity > 0.0f && run.font_size > 0.0f; };
    for (size_t i = 0, shaded = 0; i < box.inline_runs.size(); ++i) {
        const InlineRun& run = box.inline_runs[i];
        if (!shown(run)) continue;
        const float rop = op * run.opacity;
        if (i >= shaded && run.ink && !run.ink->shadows.empty()) {
            const auto same = [&](const InlineRun& r) { return shown(r) && r.ink == run.ink && r.opacity == run.opacity && r.background.transparent(); };
            for (shaded = i + 1; shaded < box.inline_runs.size() && same(box.inline_runs[shaded]);) ++shaded;
            if (!run.background.transparent()) DisplayList::fill_rect_into(out, run.rect, run.background, run.border_radii, rop);
            paint_text_shadows(&run, shaded - i, out, rop);
        } else if (!run.background.transparent()) {
            DisplayList::fill_rect_into(out, run.rect, run.background, run.border_radii, rop);
        }
        out.push_back(text_cmd(run));
        out.back().opacity = rop;
        if (run.ink && run.ink->stroke > 0.0f) {
            out.push_back(out.back());
            out.back().color = run.ink->stroke_color.value_or(run.color);
            out.back().stroke = run.ink->stroke;
            out.back().lines = {};
            if (const std::string* order = st.svg.find("paint-order"); order && order->starts_with("stroke")) std::swap(out.back(), out[out.size() - 2]);
        }
    }

    // 7. Focused text input / textarea caret
    if (st.visible && box.marks && box.marks->caret.w > 0.0f) DisplayList::fill_rect_into(out, box.marks->caret, color_or(st, "caret-color", st.color), 0.0f, op);

    if (st.visible && box.node && box.node->tag == "video" && !box.node->media_ui.captions.empty()) paint_captions(box, out, op);

    // 8. Built-in <video controls> / <audio controls> overlay bar
    if (st.visible && box.node && box.node->is_element() &&
        (box.node->tag == "video" || box.node->tag == "audio") &&
        box.node->has_attr("controls") && bb.w >= 80.0f && bb.h >= 24.0f) {
        const auto& mui = box.node->media_ui;
        const MediaBar bar(bb, box.node->tag == "video");
        DisplayList::fill_rect_into(out, bar.bar, Color::rgba(15, 23, 42, 215), (box.node->tag == "audio") ? radii : CornerRadii::zero(), op);

        // Play / Pause button
        const float btn_y = bar.bar.y + (bar.bar.h - 16.0f) * 0.5f;
        if (mui.playing) {
            DisplayList::fill_rect_into(out, {bb.x + 12.0f, btn_y + 2.0f, 3.5f, 12.0f}, Color::white(), 0.5f, op);
            DisplayList::fill_rect_into(out, {bb.x + 18.5f, btn_y + 2.0f, 3.5f, 12.0f}, Color::white(), 0.5f, op);
        } else {
            DrawCmd pl;
            pl.op = DrawOp::Text;
            pl.rect = {bb.x + 11.0f, btn_y - 1.0f, 18.0f, 18.0f};
            pl.text = ">";
            pl.color = Color::white();
            pl.font_size = 14.0f;
            pl.font_weight = 700;
            pl.opacity = op;
            out.push_back(std::move(pl));
        }

        // Mute / Unmute icon on right
        const float mute_x = bar.mute.x + 8.0f;
        DisplayList::fill_rect_into(out, {mute_x, btn_y + 4.0f, 6.0f, 8.0f},
                                    mui.muted ? Color::rgb(248, 113, 113) : Color::rgb(226, 232, 240), 1.0f, op);
        DisplayList::fill_rect_into(out, {mute_x + 7.0f, btn_y + 2.0f, 4.0f, 12.0f},
                                    mui.muted ? Color::rgb(248, 113, 113) : Color::rgb(226, 232, 240), 1.0f, op);

        // Four corners: full screen and back
        if (bar.full.w > 0.0f) {
            const float x0 = bar.full.x + 9.0f, y0 = btn_y + 1.0f, size = 14.0f, arm = 5.0f, line = 2.0f;
            const bool back = box.node->fullscreen;
            for (const bool right : {false, true}) for (const bool low : {false, true}) {
                const float x = x0 + (right ? size - arm : 0.0f), y = y0 + (low ? size - arm : 0.0f);
                DisplayList::fill_rect_into(out, {x, low != back ? y + arm - line : y, arm, line}, Color::rgb(226, 232, 240), 0.0f, op);
                DisplayList::fill_rect_into(out, {right != back ? x + arm - line : x, y, line, arm}, Color::rgb(226, 232, 240), 0.0f, op);
            }
        }

        // Timeline scrub bar
        const Rect line{bar.track.x, bar.bar.y + bar.bar.h * 0.5f - 2.5f, bar.track.w, 5.0f};
        DisplayList::fill_rect_into(out, line, Color::rgb(71, 85, 105), 2.5f, op);
        const float fill_w = line.w * std::clamp(mui.progress, 0.0f, 1.0f);
        if (fill_w > 0.5f) DisplayList::fill_rect_into(out, {line.x, line.y, fill_w, line.h}, Color::rgb(56, 189, 248), 2.5f, op);
        DisplayList::fill_rect_into(out, {line.x + fill_w - 4.0f, line.y - 2.5f, 8.0f, 10.0f}, Color::white(), 4.0f, op);
    }
}

using LayerPtr = std::shared_ptr<const LayerParams>;

// The filters with the <filter> elements that the layout found for them
FilterList painted_filters(const LayoutBox& box, const FilterList& filters, bool backdrop) {
    FilterList out = filters;
    const auto is_url = [](const FilterOp& f) { return f.kind == FilterOp::Kind::Url; };
    size_t at = backdrop && box.style->filters ? static_cast<size_t>(std::count_if(box.style->filters->begin(), box.style->filters->end(), is_url)) : 0;
    for (FilterOp& f : out) if (is_url(f) && at < box.svg_filters.size()) f.svg = box.svg_filters[at++];
    return out;
}

void paint_backdrop(const LayoutBox& box, float opacity, std::vector<DrawCmd>& out) {
    const Rect& bb = box.border_box;
    DrawCmd cmd;
    cmd.op = DrawOp::Backdrop;
    cmd.rect = bb;
    cmd.radii = box.style->resolve_border_radii(bb.w, bb.h);
    cmd.opacity = opacity;
    auto lp = std::make_shared<LayerParams>();
    for (const FilterOp& f : painted_filters(box, *box.style->backdrop_filters, true)) {
        if (f.kind == FilterOp::Kind::Opacity) cmd.opacity *= f.amount; // the page shows through by the rest
        else if (f.kind != FilterOp::Kind::DropShadow && (f.kind != FilterOp::Kind::Blur || f.amount > 0.0f)) lp->filters.push_back(f);
    }
    if (lp->filters.empty()) return;
    cmd.blur = total_blur(lp->filters);
    if (lp->filters.size() > 1 || lp->filters[0].kind != FilterOp::Kind::Blur) cmd.layer = std::move(lp);
    out.push_back(std::move(cmd));
}

// Opacity, filters and blending of a stacking context, or null if it has none.
LayerPtr layer_params_for(const LayoutBox& box) {
    const ComputedStyle& st = *box.style;
    const BlendMode blend = &box == picture_of ? BlendMode::Normal : st.mix_blend_mode;
    if (!box.clip_mask && st.opacity >= 1.0f && !st.filters && blend == BlendMode::Normal && !st.mask) return nullptr;
    auto lp = std::make_shared<LayerParams>();
    lp->opacity = st.opacity;
    lp->blend = blend;
    if (st.filters) lp->filters = painted_filters(box, *st.filters, false);
    for (FilterOp& f : lp->filters) if (f.current_color) f.color = st.color;
    return lp;
}

bool is_masked(const LayoutBox& box) { return box.style->mask || box.clip_mask; }

// Opens the layer of a box. A mask comes after the filters, which then get a layer of their own.
void open_layer(std::vector<DrawCmd>& out, const LayoutBox& box, const LayerPtr& layer) {
    if (!is_masked(box) || layer->filters.empty()) {
        out.push_back(DisplayList::push_layer_cmd(layer));
        if (has_svg_filter(layer->filters)) out.back().rect = box.border_box;
        return;
    }
    auto outer = std::make_shared<LayerParams>(*layer), inner = std::make_shared<LayerParams>();
    std::swap(outer->filters, inner->filters);
    out.push_back(DisplayList::push_layer_cmd(std::move(outer)));
    out.push_back(DisplayList::push_layer_cmd(std::move(inner)));
    if (has_svg_filter(out.back().layer->filters)) out.back().rect = box.border_box;
}

void close_layer(std::vector<DrawCmd>& out, size_t start);

// A <filter> can fill a box that has no content
bool draws_alone(const LayerParams& lp) { return std::any_of(lp.filters.begin(), lp.filters.end(), [](const FilterOp& f) { return f.svg != nullptr; }); }

// Masks what the box has painted since open_layer() and closes its layer.
void close_box_layer(std::vector<DrawCmd>& out, size_t start, const LayoutBox& box) {
    if (!is_masked(box)) { close_layer(out, start); return; }
    const size_t head = box.style->filters && !box.style->filters->empty() ? 2 : 1;
    if (out.size() == start + head && !draws_alone(*out.back().layer)) { out.resize(start); return; }
    if (head == 2) DisplayList::pop_layer_into(out);
    if (box.style->mask) paint_mask(box, out);
    if (box.clip_mask) paint_clip_mask(box, out);
    DisplayList::pop_layer_into(out);
}

// Closes the layer opened at `start`. If its commands do not overlap, a plain opacity is the same
// for each of them alone, which saves the offscreen surface.
void close_layer(std::vector<DrawCmd>& out, size_t start) {
    constexpr size_t kMaxFold = 16; // the overlap test is quadratic
    const size_t n = out.size() - start - 1;
    const LayerParams& lp = *out[start].layer;
    if (n == 0 && !draws_alone(lp)) { out.pop_back(); return; }
    bool fold = n <= kMaxFold && lp.blend == BlendMode::Normal && lp.filters.empty();
    std::vector<Rect> ink;
    for (size_t i = start + 1; fold && i < out.size(); ++i) {
        const Rect r = cmd_ink_bounds(out[i]);
        fold = !r.empty() && out[i].op != DrawOp::Backdrop;
        for (const Rect& o : ink) fold = fold && rect_intersect(o, r).empty();
        ink.push_back(r);
    }
    if (!fold) { DisplayList::pop_layer_into(out); return; }
    const float op = lp.opacity;
    out.erase(out.begin() + static_cast<ptrdiff_t>(start));
    for (size_t i = start; i < out.size(); ++i) out[i].opacity *= op;
}

struct ScLayer {
    const LayoutBox* box = nullptr;
    float opacity = 1.0f;
    int   z_index = 0;
    uint32_t paint_order = 0;
    bool  is_sc = false;
    std::vector<ClipEntry> clips;
};

struct ScScratchFrame {
    std::vector<ScLayer>   neg_sc;
    std::vector<ScLayer>   zero_pos;
    std::vector<ScLayer>   pos_sc;
    std::vector<ClipEntry> root_clips;

    void clear() {
        neg_sc.clear();
        zero_pos.clear();
        pos_sc.clear();
        root_clips.clear();
    }
};

struct PaintScratch {
    std::vector<std::unique_ptr<ScScratchFrame>> frames;

    ScScratchFrame& acquire(size_t depth) {
        if (depth >= frames.size()) frames.resize(depth + 1);
        if (!frames[depth]) frames[depth] = std::make_unique<ScScratchFrame>();
        frames[depth]->clear();
        return *frames[depth];
    }
};

// What a box is in that moves in its own way
thread_local const OwnLayer* own_layers = nullptr; // of build_display_list()

struct Around {
    bool fixed = false, sticky = false;
    bool grouped = false;     // in a layer with opacity, filters or blending
    bool holds_fixed = false; // the containing block of fixed boxes is not the view
};

void paint_stacking_context(const LayoutBox& box, std::vector<DrawCmd>& out, float inherited_opacity, Around around, bool is_root,
                            PaintScratch& scratch, size_t sc_depth, PlanePart part = PlanePart::None);

void collect_sc_layers(const LayoutBox& parent, float inherited_opacity,
                       std::vector<ClipEntry>& active_clips, uint32_t& visit_seq,
                       std::vector<ScLayer>& neg_sc, std::vector<ScLayer>& zero_pos,
                       std::vector<ScLayer>& pos_sc) {
    if (stack_low()) return;
    const bool pfg = is_flex_or_grid_container(parent);
    for_each_paint_child(parent, [&](const LayoutBox* ch) {
        const auto& cst = *ch->style;
        if (cst.visually_hidden || ch->top_layer) return;
        const float op = inherited_opacity * cst.opacity;
        if (op <= 0.0f) return;

        const uint32_t seq = visit_seq++;
        if (establishes_stacking_context(*ch, false, pfg)) {
            int z = cst.z_index_auto ? 0 : cst.z_index;
            ScLayer item{ch, inherited_opacity, z, seq, true, filter_clips_for(cst.position, active_clips)};
            if (z < 0) neg_sc.push_back(std::move(item));
            else if (z > 0) pos_sc.push_back(std::move(item));
            else zero_pos.push_back(std::move(item));
            return;
        }
        if (cst.position != Position::Static) {
            zero_pos.push_back({ch, inherited_opacity, 0, seq, false, filter_clips_for(cst.position, active_clips)});
        }

        // Propagate active overflow clips in-place (zero per-node vector copies)
        Rect cpb{};
        CornerRadii cradii{};
        const bool ch_clips = box_clip_rect(*ch, cpb, cradii);
        const bool ch_pos = (cst.position != Position::Static);
        const size_t prev_clip_count = active_clips.size();
        uint64_t cleared_abs_mask = 0;
        std::vector<size_t> cleared_abs_overflow;
        if (ch_pos && prev_clip_count > 0) {
            for (size_t ci = 0; ci < prev_clip_count; ++ci) {
                if (!active_clips[ci].applies_to_abs) {
                    active_clips[ci].applies_to_abs = true;
                    if (ci < 64) cleared_abs_mask |= (uint64_t(1) << ci);
                    else cleared_abs_overflow.push_back(ci);
                }
            }
        }
        if (ch_clips) active_clips.push_back({cpb, cradii, ch_pos});

        collect_sc_layers(*ch, op, active_clips, visit_seq, neg_sc, zero_pos, pos_sc);

        if (ch_clips) active_clips.pop_back();
        if (cleared_abs_mask != 0) {
            for (size_t ci = 0; ci < prev_clip_count && ci < 64; ++ci) {
                if (cleared_abs_mask & (uint64_t(1) << ci)) {
                    active_clips[ci].applies_to_abs = false;
                }
            }
        }
        for (size_t ci : cleared_abs_overflow) {
            active_clips[ci].applies_to_abs = false;
        }
    });
}

// CSS UI 4 3: a frame around the border box that takes no room
void paint_outline(const LayoutBox& box, std::vector<DrawCmd>& out, float op) {
    const auto& st = *box.style;
    if (!st.visible || st.outline_style == BorderStyle::None || st.outline_width <= 0.0f || st.outline_color.transparent() || box.border_box.empty()) return;
    const float grow = st.outline_width + st.outline_offset;
    const Rect& bb = box.border_box;
    DrawCmd cmd;
    cmd.op = DrawOp::BorderRect;
    cmd.rect = {bb.x - grow, bb.y - grow, bb.w + 2.0f * grow, bb.h + 2.0f * grow};
    if (cmd.rect.w <= 0.0f || cmd.rect.h <= 0.0f) return;
    cmd.radii = st.resolve_border_radii(bb.w, bb.h).grown(grow);
    cmd.bt = cmd.br = cmd.bb = cmd.bl = st.outline_width;
    cmd.ct = cmd.cr = cmd.cb = cmd.cl = st.outline_color;
    cmd.opacity = op;
    const BorderStyle how = st.outline_style;
    add_border_layers(cmd, {how, how, how, how}, out);
}

// A box that changed its place or size, without effects
OwnKind own_kind(const LayoutBox& box, bool grouped) {
    return own_layers && own_layers->places && !grouped && !box.inline_fragment && !box.next_part ? own_layers->kind(box) : OwnKind::None;
}

void paint_normal_flow_children(const LayoutBox& parent, std::vector<DrawCmd>& out, float inherited_opacity, bool grouped) {
    if (stack_low()) return;
    const bool pfg = is_flex_or_grid_container(parent);
    for_each_paint_child(parent, [&](const LayoutBox* ch) {
        const auto& cst = *ch->style;
        if (cst.visually_hidden) return;
        const float op = inherited_opacity * cst.opacity;
        if (op <= 0.0f) return;
        if (cst.position != Position::Static || establishes_stacking_context(*ch, false, pfg)) return;
        bool clip = false;
        const OwnKind own = own_kind(*ch, grouped);
        if (own != OwnKind::None) out.push_back(push_own_cmd(own));
        paint_box_self(*ch, out, op, clip);
        paint_normal_flow_children(*ch, out, op, grouped);
        paint_box_scrollbars(*ch, out, op);
        if (clip) DisplayList::pop_clip_into(out);
        paint_outline(*ch, out, op);
        if (own != OwnKind::None) out.push_back(pop_move_cmd());
    });
}

void paint_context_content(const LayoutBox& box, std::vector<DrawCmd>& out, float inherited_opacity, Around around, bool is_root,
                           PaintScratch& scratch, size_t sc_depth, PlanePart part) {
    const bool as_plane = part != PlanePart::None;
    const auto& st = *box.style;
    if (st.visually_hidden || stack_low()) return;
    if (inherited_opacity * st.opacity <= 0.0f) return;
    const float op = inherited_opacity; // the context's own opacity applies to its layer

    if (!as_plane && st.shares_3d_space() && &box != picture_of) {
        for (const Plane3d& p : planes_of(box)) {
            const Planar to(p.m);
            const bool moved = to != Planar();
            if (moved) DisplayList::push_transform_into(out, to, p.box->border_box);
            paint_stacking_context(*p.box, out, op, around, is_root && p.box == &box, scratch, sc_depth + 1, p.part);
            if (moved) DisplayList::pop_transform_into(out);
        }
        return;
    }
    Planar xform;
    if (!as_plane && has_3d_context(box) && &box != picture_of) {
        const Mat4 m = box_matrix(box);
        if (st.backface_hidden && m.shows_back()) return;
        xform = Planar(m);
    }
    const bool pushed_transform = xform != Planar();
    if (pushed_transform) DisplayList::push_transform_into(out, xform, box.border_box);

    const bool pushed_clip_path = push_clip_path_if_any(box, out);

    // The backdrop is everything painted so far, so it is filtered before the layer of the box starts.
    if (st.visible && st.backdrop_filters && !box.border_box.empty() && &box != picture_of) paint_backdrop(box, op * st.opacity, out);

    LayerPtr layer = layer_params_for(box);
    const size_t layer_at = out.size();
    if (layer) open_layer(out, box, layer);

    bool clip = false;
    if (part != PlanePart::Content) paint_box_self(box, out, op, clip, PlanePart::Background);
    if (part == PlanePart::Background) return; // without effects, they would flatten the space
    const size_t content_at = out.size();
    paint_box_self(box, out, op, clip, PlanePart::Content);
    const size_t content_size = out.size() - content_at - (clip ? 1 : 0);

    if (box.children.empty()) {
        paint_box_scrollbars(box, out, op);
        if (clip) DisplayList::pop_clip_into(out);
        paint_outline(box, out, op);
        if (layer) close_box_layer(out, layer_at, box);
        if (pushed_clip_path) DisplayList::pop_clip_into(out);
        if (pushed_transform) DisplayList::pop_transform_into(out);
        return;
    }

    Rect self_clip_pb{};
    CornerRadii self_clip_radii{};
    if (clip && !box_clip_rect(box, self_clip_pb, self_clip_radii)) self_clip_pb = box.border_box;
    const bool is_fixed_cb = box.node && contains_fixed(box.node, st);
    around.holds_fixed |= is_fixed_cb;

    ScScratchFrame& sf = scratch.acquire(sc_depth);
    auto& neg_sc     = sf.neg_sc;
    auto& zero_pos   = sf.zero_pos;
    auto& pos_sc     = sf.pos_sc;
    auto& root_clips = sf.root_clips;
    uint32_t visit_seq = 0;
    collect_sc_layers(box, op, root_clips, visit_seq, neg_sc, zero_pos, pos_sc);
    if (as_plane && st.shares_3d_space()) // painted in the order of their depth
        for (auto* list : {&neg_sc, &zero_pos, &pos_sc})
            list->erase(std::remove_if(list->begin(), list->end(), [](const ScLayer& sc) { return is_plane(*sc.box); }), list->end());

    auto by_z_and_order = [](const ScLayer& a, const ScLayer& b) {
        if (a.z_index != b.z_index) return a.z_index < b.z_index;
        return a.paint_order < b.paint_order;
    };
    std::stable_sort(neg_sc.begin(), neg_sc.end(), by_z_and_order);
    std::stable_sort(zero_pos.begin(), zero_pos.end(), [](const ScLayer& a, const ScLayer& b) {
        return a.paint_order < b.paint_order;
    });
    std::stable_sort(pos_sc.begin(), pos_sc.end(), by_z_and_order);

    // A stacking context isolates the blending of its descendants from what is below it.
    if (!layer && !is_root) {
        auto blends = [](const std::vector<ScLayer>& v) {
            return std::any_of(v.begin(), v.end(), [](const ScLayer& sc) {
                return sc.is_sc && sc.box->style->mix_blend_mode != BlendMode::Normal;
            });
        };
        if (blends(neg_sc) || blends(zero_pos) || blends(pos_sc)) {
            layer = std::make_shared<LayerParams>();
            out.insert(out.begin() + static_cast<ptrdiff_t>(layer_at), DisplayList::push_layer_cmd(layer));
        }
    }

    around.grouped |= layer != nullptr;
    auto paint_sc_item = [&](const ScLayer& sc) {
        // CSS 2.1 §11.1.1 / CSS Transforms L1: overflow clips only apply to descendants whose
        // containing block chain passes through `box`. Do not clip `position: fixed` descendants
        // (unless `box` establishes a fixed-pos CB) or `position: absolute` descendants of a static box.
        const Position sc_pos = sc.box->style->position;
        const bool bypass_self_clip = clip && !is_fixed_cb &&
            (sc_pos == Position::Fixed || (sc_pos == Position::Absolute && st.position == Position::Static));
        if (bypass_self_clip) DisplayList::pop_clip_into(out);

        for (const auto& ce : sc.clips) DisplayList::push_clip_into(out, ce.rect, ce.radii);
        if (sc.is_sc) {
            paint_stacking_context(*sc.box, out, sc.opacity, around, false, scratch, sc_depth + 1);
        } else {
            const float iop = sc.opacity * sc.box->style->opacity;
            bool iclip = false;
            const OwnKind own = own_kind(*sc.box, around.grouped);
            if (own != OwnKind::None) out.push_back(push_own_cmd(own));
            paint_box_self(*sc.box, out, iop, iclip);
            paint_normal_flow_children(*sc.box, out, iop, around.grouped);
            paint_box_scrollbars(*sc.box, out, iop);
            if (iclip) DisplayList::pop_clip_into(out);
            paint_outline(*sc.box, out, iop);
            if (own != OwnKind::None) out.push_back(pop_move_cmd());
        }
        for (size_t i = 0; i < sc.clips.size(); ++i) DisplayList::pop_clip_into(out);
        if (bypass_self_clip) DisplayList::push_clip_into(out, self_clip_pb, self_clip_radii);
    };

    // CSS 2.1 Appendix E painting order:
    // (1) Negative z-index stacking contexts
    if (!neg_sc.empty()) { // below the text of the box
        const auto own = out.end() - static_cast<ptrdiff_t>(content_size);
        std::vector<DrawCmd> content(std::make_move_iterator(own), std::make_move_iterator(out.end()));
        out.erase(own, out.end());
        for (const auto& sc : neg_sc) paint_sc_item(sc);
        std::move(content.begin(), content.end(), std::back_inserter(out));
    }
    // (2) Non-positioned normal flow descendants in order-modified document order
    paint_normal_flow_children(box, out, op, around.grouped);
    // (3) Positioned z-index: auto / 0 boxes and z-index: 0 stacking contexts in order-modified document order
    for (const auto& item : zero_pos) paint_sc_item(item);
    // (4) Positive z-index stacking contexts
    for (const auto& sc : pos_sc) paint_sc_item(sc);

    paint_box_scrollbars(box, out, op);
    if (clip) DisplayList::pop_clip_into(out);
    paint_outline(box, out, op);
    if (layer) close_box_layer(out, layer_at, box);
    if (pushed_clip_path) DisplayList::pop_clip_into(out);
    if (pushed_transform) DisplayList::pop_transform_into(out);
}

void paint_stacking_context(const LayoutBox& box, std::vector<DrawCmd>& out, float inherited_opacity, Around around, bool is_root,
                            PaintScratch& scratch, size_t sc_depth, PlanePart part) {
    if (has_own_picture(box)) return;
    if (named_boxes && box.node && !box.generated && box.style->transition_name && std::find(named_boxes->begin(), named_boxes->end(), box.node) == named_boxes->end())
        named_boxes->push_back(box.node);
    const bool whole = part == PlanePart::None && !around.fixed;
    const bool fixed = whole && !around.holds_fixed && box.style->position == Position::Fixed;
    const bool sticky = whole && !fixed && !around.sticky && box.is_sticky;
    if (fixed) out.push_back(push_move_cmd(true));
    else if (sticky) out.push_back(push_move_cmd(false, box.sticky));
    // Inside of that: its own motion is what the layer has
    const ComputedStyle& st = *box.style;
    const bool may = own_layers && own_layers->kind && part == PlanePart::None && !is_root && !around.grouped &&
                     (own_layers->places || st.opacity < 1.0f || st.filters || st.backdrop_filters || st.has_any_transform());
    const OwnKind own = may ? own_layers->kind(box) : OwnKind::None;
    if (own != OwnKind::None) out.push_back(push_own_cmd(own));
    around.fixed |= fixed;
    around.sticky |= sticky;
    paint_context_content(box, out, inherited_opacity, around, is_root, scratch, sc_depth, part);
    if (own != OwnKind::None) out.push_back(pop_move_cmd());
    if (fixed || sticky) out.push_back(pop_move_cmd());
}

} // namespace

// The outline of a text as a picture, drawn where the renderers put the text
static void draw_outline(DrawCmd& c, FontEngine& fonts) {
    const FontMetrics fm = fonts.metrics(c.font_family, c.font_size, c.font_weight, c.font_italic, c.font_families.get());
    const float more = std::ceil(c.stroke * 2.0f + c.font_size * 0.5f); // for corners and what reaches beyond its advance
    const float x = std::floor(c.rect.x) - more, y = std::floor(c.rect.y) - more;
    const int w = static_cast<int>(std::ceil(c.rect.w + more * 2.0f)) + 1, h = static_cast<int>(std::ceil(c.rect.h + more * 2.0f)) + 1;
    // The same picture as long as nothing changes, so that the renderers need not take a new one
#ifndef BRWSR_KRNL
    static std::mutex mu;
    std::lock_guard<std::mutex> lk(mu);
#endif
    static auto* made = new std::unordered_map<std::string, std::shared_ptr<Image>>();
    constexpr size_t kMaxKept = 256;
    char numbers[192];
    const float pen = c.rect.x - x, base = std::round(c.rect.y + std::floor((c.rect.h - fm.ascent - fm.descent) * 0.5f) + fm.ascent) - y;
    std::snprintf(numbers, sizeof numbers, "%llx %d %d %d %d %d %g %g %g %g %g %g %02x%02x%02x%02x ", static_cast<unsigned long long>(c.font_key), c.font_weight, c.font_italic ? 1 : 0, static_cast<int>(c.flow.direction) | (c.flow.joins_before ? 8 : 0) | (c.flow.joins_after ? 16 : 0), w, h,
                  static_cast<double>(c.font_size), static_cast<double>(c.stroke), static_cast<double>(c.letter_spacing), static_cast<double>(c.word_spacing), static_cast<double>(pen), static_cast<double>(base), c.color.r, c.color.g, c.color.b, c.color.a);
    if (made->size() > kMaxKept) made->clear();
    std::shared_ptr<Image>& picture = (*made)[numbers + c.text];
    DrawCmd out;
    out.op = DrawOp::Image;
    out.rect = {x, y, static_cast<float>(w), static_cast<float>(h)};
    out.opacity = c.opacity;
    if (picture) {
        out.image = picture;
        c = std::move(out);
        return;
    }
    Canvas2D canvas(nullptr, w, h);
    canvas.set_font(c.font_family, c.font_families, c.font_size, c.font_weight, c.font_italic);
    canvas.set_stroke_color(c.color);
    canvas.set_line_width(c.stroke);
    canvas.set_miter_limit(4.0f);
    canvas.set_run(c.spacing(), c.flow);
    canvas.stroke_text(c.text, pen, base, fonts);
    out.image = picture = canvas.image();
    c = std::move(out);
}

// Notes which fonts the text has, so that it counts as changed when others came for the same names
static void note_fonts(std::vector<DrawCmd>& cmds, FontEngine& fonts) {
    const DrawCmd* last = nullptr;
    for (DrawCmd& c : cmds) {
        if (c.op != DrawOp::Text) continue;
        const bool same = last && last->font_families == c.font_families && last->font_family == c.font_family && last->font_weight == c.font_weight && last->font_italic == c.font_italic;
        c.font_key = same ? last->font_key : fonts.font_cache_key(c.font_family, c.font_weight, c.font_italic, c.font_families.get());
        if (c.stroke > 0.0f) draw_outline(c, fonts);
        else last = &c;
    }
}

bool visible_part(const LayoutBox& box, Rect& out) {
    CornerRadii radii;
    return box_clip_rect(box, out, radii);
}

void build_display_list(const LayoutBox* root, DisplayList& out, bool transparent_canvas, FontEngine* fonts, const OwnLayer& own_layer) {
    out.cmds.clear();
    out.layers.clear();
    ++out.generation;
    if (!root) {
        out.content_height = 0.0f;
        return;
    }

    // The canvas takes the background of the root element or else of the body, which then paint none
    canvas_background = nullptr;
    auto has_background = [](const ComputedStyle& st) { return !st.background.transparent() || st.bg; };
    if (has_background(root->style)) canvas_background = root;
    else
        for (const auto& ch : root->children)
            if (ch->node && ch->node->tag == "body") { if (has_background(ch->style)) canvas_background = ch.get(); break; }
    Color clear = canvas_background && !has_own_picture(*root) ? Color(canvas_background->style->background) : Color::clear();
    if (!transparent_canvas) {
        if (clear.transparent()) {
            clear = canvas_color(root->style->dark);
        } else if (clear.a < 255) {
            const Color paper = canvas_color(root->style->dark);
            const uint32_t a = clear.a;
            const uint32_t inv = 255u - a;
            clear = Color::rgb(
                static_cast<uint8_t>((static_cast<uint32_t>(clear.r) * a + paper.r * inv + 127u) / 255u),
                static_cast<uint8_t>((static_cast<uint32_t>(clear.g) * a + paper.g * inv + 127u) / 255u),
                static_cast<uint8_t>((static_cast<uint32_t>(clear.b) * a + paper.b * inv + 127u) / 255u));
        }
    }
    out.clear_color = clear;
    out.content_height = std::max(root->border_box.h, root->scroll_h);

    if (canvas_background && canvas_background->style->bg.clips_to_text()) canvas_background = nullptr;
    if (canvas_background && canvas_background->style->bg && !has_own_picture(*root)) {
        // Placed in the box of the root element, painted on all of the page and what is visible below it
        constexpr float kBelow = 8192.0f;
        const Rect all{0.0f, 0.0f, std::max(root->border_box.x + root->border_box.w, root->scroll_w), out.content_height + kBelow};
        FillArea area(*root);
        area.font_size = canvas_background->style->font_size;
        const bool group = blends_layers(canvas_background->style->bg);
        if (group) {
            open_layer(out.cmds, BlendMode::Normal);
            DisplayList::fill_rect_into(out.cmds, all, out.clear_color, {}, 1.0f);
        }
        paint_fill_layers(out.cmds, area, canvas_background->style->bg, canvas_background->bg_images, 1.0f, &all);
        if (group) DisplayList::pop_layer_into(out.cmds);
    }

    PaintScratch scratch;
    own_layers = &own_layer;
    caption_fonts = fonts;
    paint_stacking_context(*root, out.cmds, 1.0f, {}, true, scratch, 0);
    const bool alone = has_own_picture(*root);
    for (const LayoutBox* b : root->top_layer_boxes()) {
        const bool transition = b->node && b->node->is_transition_part();
        if (alone ? transition : !transition || picture_of != root) paint_stacking_context(*b, out.cmds, 1.0f, {}, false, scratch, 0);
    }
    own_layers = nullptr;
    caption_fonts = nullptr;
    split_moving_layers(std::move(out.cmds), out);
    canvas_background = nullptr;
    if (!fonts) return;
    note_fonts(out.cmds, *fonts);
    for (MovingLayer& l : out.layers) note_fonts(l.cmds, *fonts);
}

namespace {

// While a picture is painted inside of another list
struct PaintingPicture {
    const LayoutBox* const of = picture_of;
    const LayoutBox* const canvas = canvas_background;
    const OwnLayer* const own = own_layers;
    FontEngine* const fonts = caption_fonts;
    explicit PaintingPicture(const LayoutBox& box) { picture_of = &box, own_layers = nullptr; }
    ~PaintingPicture() { picture_of = of, canvas_background = canvas, own_layers = own, caption_fonts = fonts; }
};

// What of the page is seen in `view`, its corner at 0, 0
void paint_page_view(const LayoutBox& root, const Rect& view, std::vector<DrawCmd>& out) {
    const PaintingPicture painting(root);
    DisplayList list;
    build_display_list(&root, list, true, caption_fonts);
    flatten_layers(list, view.y, view.x + view.w, view.h);
    DisplayList::push_clip_into(out, {0.0f, 0.0f, view.w, view.h});
    const float to[6] = {1.0f, 0.0f, 0.0f, 1.0f, -view.x, 0.0f};
    if (view.x != 0.0f) DisplayList::push_transform_into(out, to, {view.x, 0.0f, view.w, view.h});
    std::move(list.cmds.begin(), list.cmds.end(), std::back_inserter(out));
    if (view.x != 0.0f) DisplayList::pop_transform_into(out);
    DisplayList::pop_clip_into(out);
}

void paint_element(const LayoutBox& box, std::vector<DrawCmd>& out) {
    const PaintingPicture painting(box);
    PaintScratch scratch;
    Around still; // it moves with the picture
    still.fixed = still.sticky = still.grouped = true;
    paint_stacking_context(box, out, 1.0f, still, false, scratch, 0);
}

void paint_transition_picture(const LayoutBox& box, std::vector<DrawCmd>& out, float op) {
    const Document& doc = *box.node->owner_doc;
    if (!doc.transition) return;
    const auto it = doc.transition->pictures.find(box.node);
    if (it == doc.transition->pictures.end()) return;
    const TransitionPicture& p = it->second;
    const Rect& cb = box.content_box;
    if (cb.empty() || !(p.width > 0.0f) || !(p.height > 0.0f)) return;
    NaturalSize natural;
    natural.ratio = true;
    Rect to = fit_object(*box.style, cb, p.width, p.height, natural);
    if (to.empty()) to = cb;
    const float sx = to.w / p.width, sy = to.h / p.height;
    const bool clip = box.style->overflow_x != Overflow::Visible;
    if (clip) DisplayList::push_clip_into(out, cb, box.style->resolve_border_radii(box.border_box.w, box.border_box.h).grown(-box.style->border_top, -box.style->border_right, -box.style->border_bottom, -box.style->border_left));
    if (p.image) {
        DrawCmd cmd;
        cmd.op = DrawOp::Image;
        cmd.rect = {to.x + p.x * sx, to.y + p.y * sy, p.w * sx, p.h * sy};
        cmd.image = p.image;
        cmd.opacity = op;
        out.push_back(std::move(cmd));
    } else {
        const LayoutBox* root = &box;
        while (root->parent) root = root->parent;
        const Node* const element = doc.find_by_node_id(p.element);
        if (const LayoutBox* of = element ? root->find_box(element) : nullptr) {
            const bool page = of == root;
            const float x = page ? 0.0f : of->border_box.x, y = page ? 0.0f : of->border_box.y;
            const float m[6] = {sx, 0.0f, 0.0f, sy, to.x - x * sx, to.y - y * sy};
            if (op < 1.0f) open_layer(out, BlendMode::Normal, op);
            DisplayList::push_transform_into(out, m, {x, y, p.width, p.height});
            if (page) paint_page_view(*of, {p.view_x, p.view_y, p.width, p.height}, out);
            else paint_element(*of, out);
            DisplayList::pop_transform_into(out);
            if (op < 1.0f) DisplayList::pop_layer_into(out);
        }
    }
    if (clip) DisplayList::pop_clip_into(out);
}

} // namespace

std::vector<const Node*> named_in_paint_order(const LayoutBox& root) {
    std::vector<const Node*> out;
    DisplayList list;
    named_boxes = &out;
    build_display_list(&root, list, true);
    named_boxes = nullptr;
    return out;
}

std::shared_ptr<Image> draw_element_picture(const LayoutBox& box, const Rect& view, float scale, FontEngine& fonts, Rect& place) {
    FontEngine* const around = std::exchange(caption_fonts, &fonts);
    DisplayList list;
    list.clear_color = Color::clear();
    DisplayList::push_transform_into(list.cmds, Planar{}, box.border_box);
    if (!box.parent) {
        paint_page_view(box, view, list.cmds);
        place = {0.0f, 0.0f, view.w, view.h};
    } else {
        paint_element(box, list.cmds);
        const DisplayIndex index(list.cmds);
        const GroupInfo* all = index.group_at(0);
        place = all ? rect_union(all->content, box.border_box) : box.border_box;
        // More than that is not kept: three times the window around what is in it
        if (place.w * place.h > 9.0f * view.w * view.h) place = rect_intersect(place, {view.x - view.w, view.y - view.h, 3.0f * view.w, 3.0f * view.h});
        place = {std::floor(place.x), std::floor(place.y), std::ceil(place.x + place.w) - std::floor(place.x), std::ceil(place.y + place.h) - std::floor(place.y)};
    }
    caption_fonts = around;
    DisplayList::pop_transform_into(list.cmds);
    const int w = static_cast<int>(std::ceil(place.w * scale)), h = static_cast<int>(std::ceil(place.h * scale));
    if (w <= 0 || h <= 0) return nullptr;
    const float to[6] = {scale, 0.0f, 0.0f, scale, -place.x * scale, -place.y * scale};
    list.cmds.front().transform = Planar(to);
    list.content_height = static_cast<float>(h);
    note_fonts(list.cmds, fonts);
    SoftwareRenderer canvas;
    canvas.resize(w, h);
    canvas.render(list, fonts);
    place = {place.x - (box.parent ? box.border_box.x : 0.0f), place.y - (box.parent ? box.border_box.y : 0.0f), static_cast<float>(w) / scale, static_cast<float>(h) / scale};
    return canvas.image();
}

std::shared_ptr<Image> draw_box_picture(const LayoutBox& box, const Rect& area, int w, int h, FontEngine& fonts) {
    if (w <= 0 || h <= 0 || area.empty()) return nullptr;
    DisplayList list;
    list.clear_color = Color::clear();
    list.content_height = static_cast<float>(h);
    const float sx = static_cast<float>(w) / area.w, sy = static_cast<float>(h) / area.h;
    const float to[6] = {sx, 0.0f, 0.0f, sy, -area.x * sx, -area.y * sy};
    DisplayList::push_transform_into(list.cmds, Planar(to), box.border_box);
    PaintScratch scratch;
    paint_stacking_context(box, list.cmds, 1.0f, {}, false, scratch, 0);
    DisplayList::pop_transform_into(list.cmds);
    note_fonts(list.cmds, fonts);
    SoftwareRenderer canvas;
    canvas.resize(w, h);
    canvas.render(list, fonts);
    return canvas.image();
}

void draw_svg_mask_layers(const FillStyle& m, const std::vector<MaskPicture>& pictures, const Rect& stroke, const Rect& fill, const Rect& view, const Rect& all, float font_size, const Planar& to_px, uint8_t* rgba, int w, int h) {
    FillArea area(stroke, {});
    area.px_w = std::hypot(to_px.v[0], to_px.v[1]);
    area.px_h = std::hypot(to_px.v[2], to_px.v[3]);
    area.padding = area.content = fill;
    area.view = view;
    area.font_size = font_size;
    DisplayList dl;
    dl.clear_color = Color::clear();
    paint_mask_layers(m, dl.cmds, [&](size_t i, bool element) {
        if (element) {
            paint_mask_picture(dl.cmds, pictures[i].image, pictures[i].at);
            return;
        }
        DisplayList::push_transform_into(dl.cmds, to_px);
        paint_fill_layer(dl.cmds, area, m, i, pictures[i].image, 1.0f, FillBox::Border, FillStyle::at(m.clips, i, FillBox::Border) == FillBox::None ? &all : nullptr);
        DisplayList::pop_transform_into(dl.cmds);
    }, [&](size_t i) { return !m.images[i].element.empty() && !pictures[i].image; });
    SoftwareRenderer::render_band(dl, nullptr, rgba, w, h, 0.0f);
}

} // namespace brwsr
