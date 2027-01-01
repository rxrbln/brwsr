// LayoutBox tree to viewport-independent layered DisplayList painter
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/paint.h"
#include "layout/space3d.h"
#include "core/stack.h"
#include "core/str.h"
#include "core/url.h"
#include "gfx/display_index.h"
#include "gfx/gl_tex_retire.h"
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
    Display d = box.style.display;
    return d == Display::Flex || d == Display::InlineFlex ||
           d == Display::Grid || d == Display::InlineGrid;
}

bool establishes_stacking_context(const LayoutBox& box, bool is_root, bool parent_flex_or_grid = false) {
    if (is_root) return true;
    const auto& st = box.style;
    if (st.position == Position::Fixed || st.position == Position::Sticky) return true;
    // CSS 2.1 §9.9 + CSS Flexbox L1 §5.4 + CSS Grid L1 §5.4:
    // Positioned boxes OR flex/grid items with non-auto z-index establish stacking contexts.
    if (!st.z_index_auto && (st.position != Position::Static || parent_flex_or_grid)) return true;
    // CSS Color 3 / Filter Effects L1-2 / Compositing L1 / Containment L2 / Transforms L1:
    // Note: overflow: hidden/scroll/auto does NOT establish a stacking context (CSS 2.1 §9.9.1).
    if (st.opacity < 1.0f || st.isolate || st.mix_blend_mode != BlendMode::Normal ||
        st.backdrop_blur > 0.0f || st.clip_path.kind != ClipPath::Kind::None ||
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
    const auto& st = box.style;
    const bool is_form_clip = (box.node && box.node->is_element() &&
                               (box.node->tag == "input" || box.node->tag == "textarea" || box.node->tag == "select"));
    // CSS Overflow L3 §3.1: `overflow-x: clip` with `overflow-y: visible` (and vice versa)
    // clips ONLY the clipped axis, leaving the visible axis unclipped. Scroll-container values
    // (`hidden`/`scroll`/`auto`) already compute the opposite axis to `auto`/`hidden` in style.cc.
    const bool is_root_or_body = (box.node && box.node->is_element() &&
                                  (box.node->tag == "html" || box.node->tag == "body"));
    const bool fallback_both = (st.overflow_x == Overflow::Visible && st.overflow_y == Overflow::Visible &&
                                st.overflow != Overflow::Visible);
    const bool clip_x = is_form_clip || fallback_both || (st.overflow_x != Overflow::Visible);
    // CSS Overflow L3 §3.2: overflow on <html>/<body> propagates to the viewport rather than
    // clipping document content in document space (e.g. `html { height: 100%; overflow-x: hidden }`).
    const bool clip_y = !is_root_or_body && (is_form_clip || fallback_both || (st.overflow_y != Overflow::Visible));
    if (!clip_x && !clip_y) return false;

    const Rect bb = box.border_box;
    constexpr float kUnclippedMin = -1e6f;
    constexpr float kUnclippedSpan = 2e6f;
    out_pb = {
        clip_x ? (bb.x + st.border_left) : kUnclippedMin,
        clip_y ? (bb.y + st.border_top) : kUnclippedMin,
        clip_x ? std::max(0.0f, bb.w - st.border_left - st.border_right) : kUnclippedSpan,
        clip_y ? std::max(0.0f, bb.h - st.border_top - st.border_bottom) : kUnclippedSpan
    };
    if (clip_x && clip_y) {
        const CornerRadii outer = st.resolve_border_radii(bb.w, bb.h);
        out_radii = {
            std::max(0.0f, outer.tl - std::max(st.border_top, st.border_left)),
            std::max(0.0f, outer.tr - std::max(st.border_top, st.border_right)),
            std::max(0.0f, outer.br - std::max(st.border_bottom, st.border_right)),
            std::max(0.0f, outer.bl - std::max(st.border_bottom, st.border_left)),
        };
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
        const auto& cst = ch->style;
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
            int oa = (a->style.position == Position::Absolute || a->style.position == Position::Fixed) ? 0 : a->style.order;
            int ob = (b->style.position == Position::Absolute || b->style.position == Position::Fixed) ? 0 : b->style.order;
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
        for (const auto& ch : parent.children) fn(ch.get());
        return;
    }
    std::vector<const LayoutBox*> ordered;
    sort_children_for_paint(parent, ordered);
    for (const LayoutBox* ch : ordered) fn(ch);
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
    const auto& st = box.style;
    const auto& cp = st.clip_path;
    if (cp.kind == ClipPath::Kind::None) return false;
    const Rect bb = box.border_box;
    if (bb.empty()) return false;
    auto res_x = [&](const Length& l) { return l.resolve(bb.w, st.font_size, 16.0f, bb.w, bb.h); };
    auto res_y = [&](const Length& l) { return l.resolve(bb.h, st.font_size, 16.0f, bb.w, bb.h); };

    if (cp.kind == ClipPath::Kind::Inset) {
        float t = std::max(0.0f, res_y(cp.inset_t));
        float r = std::max(0.0f, res_x(cp.inset_r));
        float b = std::max(0.0f, res_y(cp.inset_b));
        float l = std::max(0.0f, res_x(cp.inset_l));
        Rect ir{bb.x + l, bb.y + t, std::max(0.0f, bb.w - l - r), std::max(0.0f, bb.h - t - b)};
        float rad = std::max(0.0f, cp.inset_radius.resolve(std::min(ir.w, ir.h), st.font_size, 16.0f, bb.w, bb.h));
        DisplayList::push_clip_into(out, ir, rad);
        return true;
    }
    if (cp.kind == ClipPath::Kind::Circle) {
        float cx = bb.x + res_x(cp.cx);
        float cy = bb.y + res_y(cp.cy);
        float rad = 0.0f;
        if (cp.rx.is_auto()) {
            float dx = cp.farthest_side ? std::max(cx - bb.x, bb.x + bb.w - cx) : std::min(cx - bb.x, bb.x + bb.w - cx);
            float dy = cp.farthest_side ? std::max(cy - bb.y, bb.y + bb.h - cy) : std::min(cy - bb.y, bb.y + bb.h - cy);
            rad = cp.farthest_side ? std::max(dx, dy) : std::min(dx, dy);
        } else {
            float diag = std::hypot(bb.w, bb.h) / std::sqrt(2.0f);
            rad = std::max(0.0f, cp.rx.resolve(diag, st.font_size, 16.0f, bb.w, bb.h));
        }
        auto geo = std::make_shared<ClipGeo>();
        geo->shape = ClipShape::Circle;
        geo->cx = cx; geo->cy = cy; geo->rx = rad; geo->ry = rad;
        DisplayList::push_clip_geo_into(out, {cx - rad, cy - rad, rad * 2.0f, rad * 2.0f}, std::move(geo));
        return true;
    }
    if (cp.kind == ClipPath::Kind::Ellipse) {
        float cx = bb.x + res_x(cp.cx);
        float cy = bb.y + res_y(cp.cy);
        float rx = cp.rx.is_auto()
            ? (cp.farthest_side ? std::max(cx - bb.x, bb.x + bb.w - cx) : std::min(cx - bb.x, bb.x + bb.w - cx))
            : std::max(0.0f, res_x(cp.rx));
        float ry = cp.ry.is_auto()
            ? (cp.farthest_side ? std::max(cy - bb.y, bb.y + bb.h - cy) : std::min(cy - bb.y, bb.y + bb.h - cy))
            : std::max(0.0f, res_y(cp.ry));
        auto geo = std::make_shared<ClipGeo>();
        geo->shape = ClipShape::Ellipse;
        geo->cx = cx; geo->cy = cy; geo->rx = rx; geo->ry = ry;
        DisplayList::push_clip_geo_into(out, {cx - rx, cy - ry, rx * 2.0f, ry * 2.0f}, std::move(geo));
        return true;
    }
    if (cp.kind == ClipPath::Kind::Polygon && cp.points.size() >= 3) {
        auto geo = std::make_shared<ClipGeo>();
        geo->shape = ClipShape::Polygon;
        geo->even_odd = cp.even_odd;
        geo->poly.reserve(cp.points.size());
        float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
        for (const auto& pt : cp.points) {
            float px = bb.x + res_x(pt.first);
            float py = bb.y + res_y(pt.second);
            geo->poly.emplace_back(px, py);
            x0 = std::min(x0, px); y0 = std::min(y0, py);
            x1 = std::max(x1, px); y1 = std::max(y1, py);
        }
        DisplayList::push_clip_geo_into(out, {x0, y0, std::max(0.0f, x1 - x0), std::max(0.0f, y1 - y0)}, std::move(geo));
        return true;
    }
    return false;
}

void paint_box_scrollbars(const LayoutBox& box, std::vector<DrawCmd>& out, float op) {
    const auto& st = box.style;
    if (!st.visible || op <= 0.001f || st.scrollbar_width == ScrollbarWidth::None || st.scrollbar_hidden) return;
    if (!box.node || !box.node->is_element()) return;
    const std::string& tag = box.node->tag;
    if (tag == "html" || tag == "body" || tag == "input" || tag == "select") return;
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
    const Color track_col = Color::rgba(15, 23, 42, 24);
    const Color thumb_col = Color::rgba(71, 85, 105, 136);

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

void intersect_clip_rect(bool& has_clip, Rect& clip_rect, const Rect& r) {
    if (!has_clip) {
        has_clip = true;
        clip_rect = r;
    } else {
        float x0 = std::max(clip_rect.x, r.x);
        float y0 = std::max(clip_rect.y, r.y);
        float x1 = std::min(clip_rect.x + clip_rect.w, r.x + r.w);
        float y1 = std::min(clip_rect.y + clip_rect.h, r.y + r.h);
        clip_rect = {x0, y0, std::max(0.0f, x1 - x0), std::max(0.0f, y1 - y0)};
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
    const auto& st = box.style;
    Rect r = box.border_box;
    if (which == FillBox::Content) return box.content_box;
    if (which == FillBox::Padding)
        r = {r.x + st.border_left, r.y + st.border_top, std::max(0.0f, r.w - st.border_left - st.border_right),
             std::max(0.0f, r.h - st.border_top - st.border_bottom)};
    return r;
}

struct FillArea {
    Rect border, padding, content;
    float font_size = 16.0f;
    CornerRadii radii; // of the border box

    explicit FillArea(const LayoutBox& box)
        : border(box.border_box), padding(fill_box_rect(box, FillBox::Padding)), content(box.content_box), font_size(box.style.font_size),
          radii(box.style.resolve_border_radii(border.w, border.h)) {}
    FillArea(const Rect& r, const CornerRadii& corners) : border(r), padding(r), content(r), radii(corners) {}

    const Rect& rect(FillBox which) const { return which == FillBox::Padding ? padding : which == FillBox::Content ? content : border; }
    // Corners of an inner box are rounder by its distance to the border box
    CornerRadii corners(FillBox which) const {
        const Rect& r = rect(which);
        const float l = r.x - border.x, t = r.y - border.y, right = border.w - r.w - l, bottom = border.h - r.h - t;
        auto inner = [](float radius, float a, float b) { return radius > 0.0f ? std::max(0.0f, radius - std::max(a, b)) : 0.0f; };
        return {inner(radii.tl, l, t), inner(radii.tr, right, t), inner(radii.br, right, bottom), inner(radii.bl, l, bottom)};
    }
};

// Paints one layer with its size, position and repetition (CSS Backgrounds 3 §3); `loaded` is its image. Without
// `clip_all` its background-clip is the limit.
void paint_fill_layer(std::vector<DrawCmd>& out, const FillArea& box, const FillStyle& fs, size_t i, const std::shared_ptr<Image>& loaded,
                      float op, FillBox default_origin, const Rect* clip_all = nullptr) {
    const FillImage& fi = fs.images[i];
    const Rect area = box.rect(FillStyle::at(fs.origins, i, default_origin));
    const FillBox clip_to = FillStyle::at(fs.clips, i, FillBox::Border);
    const Rect clip = clip_all ? *clip_all : box.rect(clip_to);
    const bool gradient = !fi.gradient.stops.empty();
    if (clip.empty() || (!gradient && (!loaded || !loaded->has_content()))) return;

    // A gradient has neither size nor ratio, an SVG may lack them; the area is in place of a missing size
    const NaturalSize natural = gradient ? NaturalSize{false, false, false} : loaded->natural;
    const float nw = natural.w || natural.ratio ? static_cast<float>(loaded->width) : area.w;
    const float nh = natural.h || natural.ratio ? static_cast<float>(loaded->height) : area.h;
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
        cmd.image = svg_at_size(loaded, w, h);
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

// Paints the mask of a box as a layer that keeps only the part of its group where the mask is.
void paint_mask(const LayoutBox& box, std::vector<DrawCmd>& out) {
    const FillStyle& m = *box.style.mask;
    const FillArea area(box);
    auto open = [&](LayerComposite how, bool luminance) {
        auto lp = std::make_shared<LayerParams>();
        lp->composite = how;
        lp->luminance = luminance;
        out.push_back(DisplayList::push_layer_cmd(std::move(lp)));
    };
    open(LayerComposite::DstIn, false);
    for (size_t i = m.images.size(); i-- > 0;) {
        // The operator of a layer combines it with those below; there are none below the last one
        const MaskComposite op = i + 1 < m.images.size() ? FillStyle::at(m.composites, i, MaskComposite::Add) : MaskComposite::Add;
        const bool element = !m.images[i].element.empty(); // has its mode already
        const bool luminance = !element && FillStyle::at(m.modes, i, MaskMode::MatchSource) == MaskMode::Luminance;
        const bool own_layer = op != MaskComposite::Add || luminance;
        if (own_layer)
            open(op == MaskComposite::Subtract ? LayerComposite::SrcOut : op == MaskComposite::Intersect ? LayerComposite::DstIn
                 : op == MaskComposite::Exclude ? LayerComposite::Xor : LayerComposite::SrcOver, luminance);
        const std::shared_ptr<Image> image = i < box.mask_images.size() ? box.mask_images[i] : nullptr;
        if (!element) {
            const Rect all = FillStyle::at(m.clips, i, FillBox::Border) == FillBox::None ? compute_subtree_bounds(box, false) : Rect{};
            paint_fill_layer(out, area, m, i, image, 1.0f, FillBox::Border, all.empty() ? nullptr : &all);
        } else if (image && i < box.mask_areas.size()) {
            DrawCmd cmd;
            cmd.op = DrawOp::Image;
            cmd.rect = box.mask_areas[i];
            cmd.rect.x += box.border_box.x;
            cmd.rect.y += box.border_box.y;
            cmd.image = image;
            out.push_back(std::move(cmd));
        }
        if (own_layer) DisplayList::pop_layer_into(out);
    }
    DisplayList::pop_layer_into(out);
}

// The box whose background is that of the canvas (CSS Backgrounds 3 §2.11), while a list is built
thread_local const LayoutBox* canvas_background = nullptr;

void paint_fill_layers(std::vector<DrawCmd>& out, const FillArea& area, const FillStyleRef& bg, const std::vector<std::shared_ptr<Image>>& images,
                       float op, const Rect* clip_all = nullptr) {
    if (!bg || area.border.empty()) return;
    for (size_t i = bg->images.size(); i-- > 0;)
        paint_fill_layer(out, area, *bg, i, i < images.size() ? images[i] : nullptr, op, FillBox::Padding, clip_all);
}

DrawCmd text_cmd(const InlineRun& run) {
    DrawCmd cmd;
    cmd.op = DrawOp::Text;
    cmd.rect = {run.rect.x + run.pad_x, run.rect.y + run.pad_y, run.rect.w - run.pad_x * 2.0f, run.rect.h - run.pad_y * 2.0f};
    cmd.text = run.text;
    cmd.color = run.color;
    cmd.font_size = run.font_size;
    cmd.font_weight = run.font_weight;
    cmd.font_italic = run.font_italic;
    cmd.font_family = run.font_family;
    cmd.font_families = run.font_families;
    cmd.letter_spacing = run.letter_spacing;
    cmd.lines = run.lines;
    return cmd;
}

// All text in a box, opaque, as the shape of background-clip: text
void paint_text_shape(const LayoutBox& box, std::vector<DrawCmd>& out) {
    for (const InlineRun& run : box.inline_runs) {
        if (!run.visible || run.opacity <= 0.0f) continue;
        out.push_back(text_cmd(run));
        out.back().color = Color::rgb(0, 0, 0);
    }
    for (const auto& ch : box.children) if (ch->style.visible) paint_text_shape(*ch, out);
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
        const auto inner = [](float r, float a, float b) { return r > 0.0f ? std::max(0.0f, r - std::max(a, b)) : 0.0f; };
        cmd.radii = {inner(all.radii.tl, from[0], from[3]), inner(all.radii.tr, from[0], from[1]), inner(all.radii.br, from[2], from[1]), inner(all.radii.bl, from[2], from[3])};
        cmd.bt = w[0]; cmd.br = w[1]; cmd.bb = w[2]; cmd.bl = w[3];
        cmd.ct = c[0]; cmd.cr = c[1]; cmd.cb = c[2]; cmd.cl = c[3];
        out.push_back(std::move(cmd));
    }
}

bool is_push_button(const Node& n) {
    if (n.tag == "button") return true;
    const std::string_view type = n.tag == "input" ? n.attr("type") : std::string_view();
    return ascii_ieq(type, "submit") || ascii_ieq(type, "button") || ascii_ieq(type, "reset");
}

void add_borders(const ComputedStyle& st, const Rect& bb, const CornerRadii& radii, float op, bool lines, std::vector<DrawCmd>& out) {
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
        cmd.ct = cmd.cr = cmd.cb = cmd.cl = Color::rgba(118, 118, 118, st.border_top_color.a);
        add_border_layers(cmd, {BorderStyle::Solid, BorderStyle::Solid, BorderStyle::Solid, BorderStyle::Solid}, out);
        return;
    }
    add_border_layers(cmd, {st.border_top_style, st.border_right_style, st.border_bottom_style, st.border_left_style}, out);
}

void paint_box_self(const LayoutBox& box, std::vector<DrawCmd>& out, float op, bool& pushed_clip, PlanePart part = PlanePart::Whole) {
    const auto& st = box.style;
    if (op <= 0.001f) return;
    Rect bb = box.border_box;
    bb.y += box.frame_top;
    bb.h -= box.frame_top;
    Rect cb = box.content_box;

    const bool lines = box.node && (box.node->tag == "hr" || box.node->tag == "iframe");
    const bool control = st.native_frame && box.node && !lines && st.border_top > 0.0f;
    const CornerRadii radii = control ? CornerRadii::uniform(is_push_button(*box.node) ? 3.0f : 1.5f) : st.resolve_border_radii(bb.w, bb.h);

    if (st.visible && part != PlanePart::Content) {
        // 1. Outset box shadows, the first on top; nothing of them is seen through the box
        const bool covered = &box != canvas_background && st.background.a == 255 && op >= 1.0f && !st.bg;
        for (auto sh = st.shadows.rbegin(); sh != st.shadows.rend(); ++sh) {
            const Rect sr{bb.x + sh->offset_x - sh->spread, bb.y + sh->offset_y - sh->spread, bb.w + sh->spread * 2.0f, bb.h + sh->spread * 2.0f};
            if (sh->inset || sh->color.transparent() || sr.empty() || (sh->blur <= 0.0f && sr == bb && sh->spread == 0.0f)) continue;
            auto sh_r = [&](float r) { return (r > 0.0f) ? std::max(0.0f, r + sh->spread) : 0.0f; };
            DrawCmd cmd;
            cmd.op = DrawOp::ShadowRect;
            cmd.rect = sr;
            cmd.color = sh->color;
            cmd.radii = {sh_r(radii.tl), sh_r(radii.tr), sh_r(radii.br), sh_r(radii.bl)};
            cmd.blur = sh->blur;
            cmd.opacity = op;
            if (!covered) {
                cmd.shadow_cut = bb;
                cmd.shadow_cut_radii = radii;
            }
            out.push_back(std::move(cmd));
        }

        // 2. Background color and images
        if (control) {
            // The own colors of a menu and of a disabled button are for the frames of pages
            const bool field = box.node->tag == "select" && st.background.a == 255, disabled = is_push_button(*box.node) && st.background.a < 255;
            DisplayList::fill_rect_into(out, bb, field ? Color::white() : disabled ? Color::rgb(238, 238, 238) : st.background, radii, op);
        } else if (&box != canvas_background && (!st.background.transparent() || st.bg)) {
            const FillArea area(box);
            auto fill = [&] {
                // The color goes as far as the image below all others
                const FillBox clip = st.bg.p && !st.bg->clips.empty() ? FillStyle::at(st.bg->clips, std::max<size_t>(st.bg->images.size(), 1) - 1, FillBox::Border)
                                                                       : FillBox::Border;
                if (!st.background.transparent() && !area.rect(clip).empty())
                    DisplayList::fill_rect_into(out, area.rect(clip), st.background, area.corners(clip), op);
                paint_fill_layers(out, area, st.bg, box.bg_images, op);
            };
            if (st.bg.clips_to_text()) paint_clipped(out, fill, [&] { paint_text_shape(box, out); });
            else fill();
        }

        // 2b. Inset box shadows (CSS Backgrounds 3, 6.1): inside the padding box, above the background, below the borders
        for (auto sh = st.shadows.rbegin(); sh != st.shadows.rend(); ++sh) {
            const Rect pb{bb.x + st.border_left, bb.y + st.border_top, std::max(0.0f, bb.w - st.border_left - st.border_right),
                          std::max(0.0f, bb.h - st.border_top - st.border_bottom)};
            if (!sh->inset || sh->color.transparent() || pb.empty()) continue;
            auto inner = [](float r, float a, float b) { return r > 0.0f ? std::max(0.0f, r - std::max(a, b)) : 0.0f; };
            DrawCmd cmd;
            cmd.op = DrawOp::ShadowRect;
            cmd.rect = pb;
            cmd.color = sh->color;
            cmd.radii = {inner(radii.tl, st.border_top, st.border_left), inner(radii.tr, st.border_top, st.border_right),
                         inner(radii.br, st.border_bottom, st.border_right), inner(radii.bl, st.border_bottom, st.border_left)};
            cmd.blur = sh->blur;
            cmd.shadow_dx = sh->offset_x;
            cmd.shadow_dy = sh->offset_y;
            cmd.shadow_spread = sh->spread;
            cmd.shadow_inset = true;
            cmd.opacity = op;
            out.push_back(std::move(cmd));
        }

        // 3. Borders
        if (st.border_top > 0 || st.border_right > 0 || st.border_bottom > 0 || st.border_left > 0) {
            std::vector<DrawCmd> borders;
            add_borders(st, bb, radii, op, lines, borders);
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

    // 5. Image / inline SVG payload (including deferred below-the-fold SVGs and live iframe/canvas/video media_image)
    std::shared_ptr<Image> draw_img = box.image;
    if (box.node && box.node->is_element() &&
        (box.node->tag == "iframe" || box.node->tag == "canvas" || box.node->tag == "video") &&
        box.node->media_image && box.node->media_image->has_content()) {
        draw_img = box.node->media_image;
    }
    if (st.visible && draw_img && draw_img->has_content()) {
        if (box.node && box.node->tag == "canvas" && draw_img == box.node->media_image) draw_img->published = true;
        DrawCmd cmd;
        cmd.op = DrawOp::Image;
        const bool beyond = draw_img == box.image && draw_img->svg_reach != SvgReach{};
        cmd.rect = beyond ? box.picture_rect() : cb;
        cmd.image = std::move(draw_img);
        const float density = box.node && box.node->tag == "img" ? std::max(1e-3f, box.node->img_density) : 1.0f;
        cmd.object = fit_object(st, cb, static_cast<float>(cmd.image->width) / density, static_cast<float>(cmd.image->height) / density, cmd.image->natural);
        if (const Rect& o = cmd.object.empty() ? cb : cmd.object; cmd.image->svg_doc) cmd.image = svg_at_size(cmd.image, o.w, o.h);
        if (beyond) cmd.object = cmd.rect;
        cmd.opacity = op;
        if (!(box.node && box.node->tag == "svg" && st.overflow_x == Overflow::Visible)) cmd.radii = {
            std::max(0.0f, radii.tl - std::max(st.border_top, st.border_left)),
            std::max(0.0f, radii.tr - std::max(st.border_top, st.border_right)),
            std::max(0.0f, radii.br - std::max(st.border_bottom, st.border_right)),
            std::max(0.0f, radii.bl - std::max(st.border_bottom, st.border_left)),
        };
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

    // 5b. Native form control indicators (checked checkbox/radio, range slider, select chevron)
    if (st.visible && box.node && box.node->is_element()) {
        if (box.node->tag == "input" && ascii_ieq(box.node->attr("type"), "range") && bb.w >= 4.0f && bb.h >= 4.0f) {
            float rmin = 0.0f, rmax = 100.0f;
            if (box.node->has_attr("min")) parse_float(box.node->attr("min"), rmin);
            if (box.node->has_attr("max")) parse_float(box.node->attr("max"), rmax);
            if (rmax <= rmin) rmax = rmin + 100.0f;
            float rval = (rmin + rmax) * 0.5f;
            std::string cv = box.node->get_control_value();
            if (!cv.empty()) parse_float(cv, rval);
            float frac = std::clamp((rval - rmin) / (rmax - rmin), 0.0f, 1.0f);
            const Color track_col = Color::rgba(148, 163, 184, 160);
            const Color fill_col  = Color::rgb(56, 189, 248);
            const Color thumb_col = Color::white();
            if (bb.w >= bb.h) {
                float th = std::clamp(bb.h * 0.25f, 3.0f, 6.0f);
                float ty = bb.y + (bb.h - th) * 0.5f;
                DisplayList::fill_rect_into(out, {bb.x, ty, bb.w, th}, track_col, th * 0.5f, op);
                if (frac > 0.0f) DisplayList::fill_rect_into(out, {bb.x, ty, bb.w * frac, th}, fill_col, th * 0.5f, op);
                float knob = std::clamp(std::min(bb.h, 14.0f), 8.0f, 16.0f);
                float kx = bb.x + frac * std::max(0.0f, bb.w - knob);
                DisplayList::fill_rect_into(out, {kx, bb.y + (bb.h - knob) * 0.5f, knob, knob}, thumb_col, knob * 0.5f, op);
            } else {
                float tw = std::clamp(bb.w * 0.45f, 3.0f, 6.0f);
                float tx = bb.x + (bb.w - tw) * 0.5f;
                DisplayList::fill_rect_into(out, {tx, bb.y, tw, bb.h}, track_col, tw * 0.5f, op);
                float knob = std::clamp(std::min(bb.w + 4.0f, 14.0f), 8.0f, 16.0f);
                float ky = bb.y + (1.0f - frac) * std::max(0.0f, bb.h - knob);
                DisplayList::fill_rect_into(out, {bb.x + (bb.w - knob) * 0.5f, ky, knob, knob}, thumb_col, knob * 0.5f, op);
            }
        } else if (box.node->tag == "input" && box.node->is_checked()) {
            std::string_view type = box.node->attr("type");
            if (ascii_ieq(type, "radio")) {
                float dot = std::max(4.0f, std::min(bb.w, bb.h) * 0.42f);
                DisplayList::fill_rect_into(out, {bb.x + (bb.w - dot) * 0.5f, bb.y + (bb.h - dot) * 0.5f, dot, dot},
                                            Color::white(), dot * 0.5f, op);
            } else if (ascii_ieq(type, "checkbox")) {
                float cx = bb.x + bb.w * 0.25f;
                float cy = bb.y + bb.h * 0.25f;
                DisplayList::fill_rect_into(out, {cx, cy + bb.h * 0.22f, bb.w * 0.22f, bb.h * 0.24f}, Color::white(), 1.0f, op);
                DisplayList::fill_rect_into(out, {cx + bb.w * 0.18f, cy + bb.h * 0.04f, bb.w * 0.36f, bb.h * 0.42f}, Color::white(), 1.0f, op);
            }
        } else if ((box.node->tag == "progress" || box.node->tag == "meter") && bb.w > 0.0f && bb.h > 0.0f) {
            const bool meter = box.node->tag == "meter";
            float lo = 0.0f, hi = 1.0f, val = 0.0f;
            if (meter) parse_float(box.node->attr("min"), lo);
            if (!parse_float(box.node->attr("max"), hi) || hi <= lo) hi = lo + 1.0f;
            const float r = st.appearance_none ? 0.0f : bb.h * 0.5f;
            DisplayList::fill_rect_into(out, bb, st.appearance_none ? Color::rgb(128, 128, 128) : Color::rgb(239, 239, 239), r, op);
            if (parse_float(box.node->attr("value"), val) && val > lo) {
                const Color fill = meter ? Color::rgb(16, 124, 16) : st.appearance_none ? Color::rgb(0, 128, 0) : Color::rgb(0, 117, 255);
                DisplayList::fill_rect_into(out, {bb.x, bb.y, bb.w * std::min(1.0f, (val - lo) / (hi - lo)), bb.h}, fill, r, op);
            }
        } else if (box.node->tag == "select" && bb.w > 20.0f && !st.appearance_none && box.node->list_rows() == 0) {
            float sx = bb.x + bb.w - 14.0f;
            float sy = bb.y + bb.h * 0.5f - 2.0f;
            DisplayList::fill_rect_into(out, {sx, sy, 8.0f, 1.5f}, st.color, 0.5f, op);
            DisplayList::fill_rect_into(out, {sx + 1.5f, sy + 2.0f, 5.0f, 1.5f}, st.color, 0.5f, op);
            DisplayList::fill_rect_into(out, {sx + 3.0f, sy + 4.0f, 2.0f, 1.5f}, st.color, 0.5f, op);
        }
    }

    if (st.visible && box.marks)
        for (const Rect& r : box.marks->selected) DisplayList::fill_rect_into(out, r, Color::rgba(59, 130, 246, 95), 0.0f, op);

    // 6. Inline text runs
    for (const auto& run : box.inline_runs) {
        if (!run.visible || run.opacity <= 0.0f || run.font_size <= 0.0f) continue;
        const float rop = op * run.opacity;
        if (!run.background.transparent()) DisplayList::fill_rect_into(out, run.rect, run.background, run.border_radii, rop);
        out.push_back(text_cmd(run));
        out.back().opacity = rop;
    }

    // 7. Focused text input / textarea caret
    if (st.visible && box.marks && box.marks->caret.w > 0.0f) DisplayList::fill_rect_into(out, box.marks->caret, st.color, 0.0f, op);

    // 8. Built-in <video controls> / <audio controls> overlay bar
    if (st.visible && box.node && box.node->is_element() &&
        (box.node->tag == "video" || box.node->tag == "audio") &&
        box.node->has_attr("controls") && bb.w >= 80.0f && bb.h >= 24.0f) {
        const auto& mui = box.node->media_ui;
        const float bar_h = (box.node->tag == "audio") ? bb.h : std::min(34.0f, bb.h);
        const float bar_y = bb.y + bb.h - bar_h;
        DisplayList::fill_rect_into(out, {bb.x, bar_y, bb.w, bar_h}, Color::rgba(15, 23, 42, 215),
                                    (box.node->tag == "audio") ? radii : CornerRadii::zero(), op);

        // Play / Pause button
        const float btn_y = bar_y + (bar_h - 16.0f) * 0.5f;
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
        const float mute_x = bb.x + bb.w - 26.0f;
        DisplayList::fill_rect_into(out, {mute_x, btn_y + 4.0f, 6.0f, 8.0f},
                                    mui.muted ? Color::rgb(248, 113, 113) : Color::rgb(226, 232, 240), 1.0f, op);
        DisplayList::fill_rect_into(out, {mute_x + 7.0f, btn_y + 2.0f, 4.0f, 12.0f},
                                    mui.muted ? Color::rgb(248, 113, 113) : Color::rgb(226, 232, 240), 1.0f, op);

        // Timeline scrub bar
        const float track_x = bb.x + 36.0f;
        const float track_w = std::max(16.0f, bb.w - 72.0f);
        const float track_y = bar_y + bar_h * 0.5f - 2.5f;
        DisplayList::fill_rect_into(out, {track_x, track_y, track_w, 5.0f}, Color::rgb(71, 85, 105), 2.5f, op);
        const float fill_w = track_w * std::clamp(mui.progress, 0.0f, 1.0f);
        if (fill_w > 0.5f) {
            DisplayList::fill_rect_into(out, {track_x, track_y, fill_w, 5.0f}, Color::rgb(56, 189, 248), 2.5f, op);
        }
        DisplayList::fill_rect_into(out, {track_x + fill_w - 4.0f, track_y - 2.5f, 8.0f, 10.0f}, Color::white(), 4.0f, op);
    }
}

using LayerPtr = std::shared_ptr<const LayerParams>;

// Opacity, filters and blending of a stacking context, or null if it has none.
LayerPtr layer_params_for(const ComputedStyle& st) {
    if (st.opacity >= 1.0f && !st.filters && st.mix_blend_mode == BlendMode::Normal && !st.mask) return nullptr;
    auto lp = std::make_shared<LayerParams>();
    lp->opacity = st.opacity;
    lp->blend = st.mix_blend_mode;
    if (st.filters) lp->filters = *st.filters;
    for (FilterOp& f : lp->filters) if (f.current_color) f.color = st.color;
    return lp;
}

// Opens the layer of a box. A mask comes after the filters, which then get a layer of their own.
void open_layer(std::vector<DrawCmd>& out, const LayoutBox& box, const LayerPtr& layer) {
    if (!box.style.mask || layer->filters.empty()) { out.push_back(DisplayList::push_layer_cmd(layer)); return; }
    auto outer = std::make_shared<LayerParams>(*layer), inner = std::make_shared<LayerParams>();
    std::swap(outer->filters, inner->filters);
    out.push_back(DisplayList::push_layer_cmd(std::move(outer)));
    out.push_back(DisplayList::push_layer_cmd(std::move(inner)));
}

void close_layer(std::vector<DrawCmd>& out, size_t start);

// Masks what the box has painted since open_layer() and closes its layer.
void close_box_layer(std::vector<DrawCmd>& out, size_t start, const LayoutBox& box) {
    if (!box.style.mask) { close_layer(out, start); return; }
    const size_t head = box.style.filters && !box.style.filters->empty() ? 2 : 1;
    if (out.size() == start + head) { out.resize(start); return; }
    if (head == 2) DisplayList::pop_layer_into(out);
    paint_mask(box, out);
    DisplayList::pop_layer_into(out);
}

// Closes the layer opened at `start`. If its commands do not overlap, a plain opacity is the same
// for each of them alone, which saves the offscreen surface.
void close_layer(std::vector<DrawCmd>& out, size_t start) {
    constexpr size_t kMaxFold = 16; // the overlap test is quadratic
    const size_t n = out.size() - start - 1;
    if (n == 0) { out.pop_back(); return; }
    const LayerParams& lp = *out[start].layer;
    bool fold = n <= kMaxFold && lp.blend == BlendMode::Normal && lp.filters.empty();
    std::vector<Rect> ink;
    for (size_t i = start + 1; fold && i < out.size(); ++i) {
        const Rect r = cmd_ink_bounds(out[i]);
        fold = !r.empty() && out[i].op != DrawOp::BackdropBlur;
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
    std::vector<ScLayer>   sticky_sc;
    std::vector<ScLayer>   fixed_sc;
    std::vector<ClipEntry> root_clips;

    void clear() {
        neg_sc.clear();
        zero_pos.clear();
        pos_sc.clear();
        sticky_sc.clear();
        fixed_sc.clear();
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

void paint_stacking_context(const LayoutBox& box, std::vector<DrawCmd>& target,
                            std::vector<StickyLayer>& sticky_out,
                            std::vector<DrawCmd>& fixed_out, float inherited_opacity,
                            bool in_fixed_layer, bool in_sticky_layer, bool is_root,
                            PaintScratch& scratch, std::vector<LayerPtr>& effects, size_t sc_depth = 0,
                            bool has_clip = false, Rect clip_rect = {}, PlanePart part = PlanePart::None);

void collect_sc_layers(const LayoutBox& parent, float inherited_opacity, bool in_fixed_layer,
                       bool in_sticky_layer, bool parent_is_root_sc,
                       std::vector<ClipEntry>& active_clips, uint32_t& visit_seq,
                       std::vector<ScLayer>& neg_sc, std::vector<ScLayer>& zero_pos,
                       std::vector<ScLayer>& pos_sc, std::vector<ScLayer>& sticky_sc,
                       std::vector<ScLayer>& fixed_sc) {
    if (stack_low()) return;
    const bool pfg = is_flex_or_grid_container(parent);
    for_each_paint_child(parent, [&](const LayoutBox* ch) {
        const auto& cst = ch->style;
        if (cst.visually_hidden || ch->top_layer) return;
        const float op = inherited_opacity * cst.opacity;
        if (op <= 0.0f) return;

        const uint32_t seq = visit_seq++;
        if (!in_fixed_layer && parent_is_root_sc && cst.position == Position::Fixed) {
            int z = cst.z_index_auto ? 0 : cst.z_index;
            if (z < 0) {
                neg_sc.push_back({ch, inherited_opacity, z, seq, true, {}});
            } else {
                fixed_sc.push_back({ch, inherited_opacity, z, seq, true, {}});
            }
            return;
        }
        if (!in_fixed_layer && !in_sticky_layer && ch->is_sticky) {
            sticky_sc.push_back({ch, inherited_opacity, cst.z_index_auto ? 0 : cst.z_index, seq, true,
                                 filter_clips_for(Position::Sticky, active_clips)});
            return;
        }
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

        collect_sc_layers(*ch, op, in_fixed_layer, in_sticky_layer, parent_is_root_sc,
                          active_clips, visit_seq, neg_sc, zero_pos, pos_sc, sticky_sc, fixed_sc);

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
    const auto& st = box.style;
    if (!st.visible || st.outline_style == BorderStyle::None || st.outline_width <= 0.0f || st.outline_color.transparent() || box.border_box.empty()) return;
    const float grow = st.outline_width + st.outline_offset;
    const Rect& bb = box.border_box;
    DrawCmd cmd;
    cmd.op = DrawOp::BorderRect;
    cmd.rect = {bb.x - grow, bb.y - grow, bb.w + 2.0f * grow, bb.h + 2.0f * grow};
    if (cmd.rect.w <= 0.0f || cmd.rect.h <= 0.0f) return;
    const CornerRadii r = st.resolve_border_radii(bb.w, bb.h);
    auto corner = [&](float v) { return v > 0.0f ? std::max(0.0f, v + grow) : 0.0f; };
    cmd.radii = {corner(r.tl), corner(r.tr), corner(r.br), corner(r.bl)};
    cmd.bt = cmd.br = cmd.bb = cmd.bl = st.outline_width;
    cmd.ct = cmd.cr = cmd.cb = cmd.cl = st.outline_color;
    cmd.opacity = op;
    const BorderStyle how = st.outline_style;
    add_border_layers(cmd, {how, how, how, how}, out);
}

void paint_normal_flow_children(const LayoutBox& parent, std::vector<DrawCmd>& out, float inherited_opacity) {
    if (stack_low()) return;
    const bool pfg = is_flex_or_grid_container(parent);
    for_each_paint_child(parent, [&](const LayoutBox* ch) {
        const auto& cst = ch->style;
        if (cst.visually_hidden) return;
        const float op = inherited_opacity * cst.opacity;
        if (op <= 0.0f) return;
        if (cst.position != Position::Static || establishes_stacking_context(*ch, false, pfg)) return;
        bool clip = false;
        paint_box_self(*ch, out, op, clip);
        paint_normal_flow_children(*ch, out, op);
        paint_box_scrollbars(*ch, out, op);
        if (clip) DisplayList::pop_clip_into(out);
        paint_outline(*ch, out, op);
    });
}

void paint_stacking_context(const LayoutBox& box, std::vector<DrawCmd>& target,
                            std::vector<StickyLayer>& sticky_out,
                            std::vector<DrawCmd>& fixed_out, float inherited_opacity,
                            bool in_fixed_layer, bool in_sticky_layer, bool is_root,
                            PaintScratch& scratch, std::vector<LayerPtr>& effects, size_t sc_depth,
                            bool has_clip, Rect clip_rect, PlanePart part) {
    const bool as_plane = part != PlanePart::None;
    const auto& st = box.style;
    if (st.visually_hidden || stack_low()) return;
    if (inherited_opacity * st.opacity <= 0.0f) return;
    const float op = inherited_opacity; // the context's own opacity applies to its layer

    const bool enter_fixed = (!in_fixed_layer && is_root && st.position == Position::Fixed);
    std::vector<DrawCmd>& out = enter_fixed ? fixed_out : target;
    const bool now_fixed = in_fixed_layer || enter_fixed;

    if (!as_plane && st.shares_3d_space()) {
        for (const Plane3d& p : planes_of(box)) {
            const Planar to(p.m);
            const bool moved = to != Planar();
            if (moved) DisplayList::push_transform_into(out, to, p.box->border_box);
            paint_stacking_context(*p.box, out, sticky_out, fixed_out, op, now_fixed, in_sticky_layer, is_root && p.box == &box, scratch, effects,
                                   sc_depth + 1, has_clip, clip_rect, p.part);
            if (moved) DisplayList::pop_transform_into(out);
        }
        return;
    }
    Planar xform;
    if (!as_plane && has_3d_context(box)) {
        const Mat4 m = box_matrix(box);
        if (st.backface_hidden && m.shows_back()) return;
        xform = Planar(m);
    }
    const bool pushed_transform = xform != Planar();
    if (pushed_transform) DisplayList::push_transform_into(out, xform, box.border_box);

    const bool pushed_clip_path = push_clip_path_if_any(box, out);

    // The backdrop is everything painted so far, so it is blurred before the layer of the box starts.
    if (st.visible && st.backdrop_blur > 0.5f && !box.border_box.empty()) {
        const Rect& bb = box.border_box;
        DrawCmd cmd;
        cmd.op = DrawOp::BackdropBlur;
        cmd.rect = bb;
        cmd.radii = st.resolve_border_radii(bb.w, bb.h);
        cmd.blur = st.backdrop_blur;
        cmd.opacity = op * st.opacity;
        out.push_back(std::move(cmd));
    }

    LayerPtr layer = layer_params_for(st);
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

    bool child_has_clip = has_clip;
    Rect child_clip = clip_rect;
    Rect self_clip_pb{};
    CornerRadii self_clip_radii{};
    if (clip) {
        if (box_clip_rect(box, self_clip_pb, self_clip_radii)) {
            intersect_clip_rect(child_has_clip, child_clip, self_clip_pb);
        } else {
            self_clip_pb = box.border_box;
            intersect_clip_rect(child_has_clip, child_clip, box.border_box);
        }
    }
    const bool is_fixed_cb = has_3d_context(box) || st.backdrop_blur > 0.0f ||
                             st.filters ||
                             st.isolate;

    ScScratchFrame& sf = scratch.acquire(sc_depth);
    auto& neg_sc     = sf.neg_sc;
    auto& zero_pos   = sf.zero_pos;
    auto& pos_sc     = sf.pos_sc;
    auto& sticky_sc  = sf.sticky_sc;
    auto& fixed_sc   = sf.fixed_sc;
    auto& root_clips = sf.root_clips;
    uint32_t visit_seq = 0;
    collect_sc_layers(box, op, now_fixed, in_sticky_layer, is_root,
                      root_clips, visit_seq, neg_sc, zero_pos, pos_sc, sticky_sc, fixed_sc);
    if (as_plane && st.shares_3d_space()) // painted in the order of their depth
        for (auto* list : {&neg_sc, &zero_pos, &pos_sc})
            list->erase(std::remove_if(list->begin(), list->end(), [](const ScLayer& sc) { return is_plane(*sc.box); }), list->end());

    // CSS 2.1 Appendix E: if a root-level position:fixed layer is overlapped by a non-fixed
    // layer that paints after it (higher z-index, or equal z-index with later paint order),
    // paint it in its true z-order slot rather than hoisting it into fixed_out above that content.
    // Compute subtree bounds lazily only for layers that could actually cover a fixed layer.
    if (!fixed_sc.empty() && (!pos_sc.empty() || !zero_pos.empty())) {
        auto rects_overlap = [](const Rect& a, const Rect& b) {
            return a.w > 0.0f && a.h > 0.0f && b.w > 0.0f && b.h > 0.0f &&
                   a.x < b.x + b.w && a.x + a.w > b.x &&
                   a.y < b.y + b.h && a.y + a.h > b.y;
        };
        std::vector<Rect> fixed_bounds(fixed_sc.size());
        std::vector<uint8_t> fixed_computed(fixed_sc.size(), 0);
        std::vector<Rect> pos_bounds(pos_sc.size());
        std::vector<uint8_t> pos_computed(pos_sc.size(), 0);
        std::vector<Rect> zero_bounds(zero_pos.size());
        std::vector<uint8_t> zero_computed(zero_pos.size(), 0);

        auto get_fixed_bounds = [&](size_t i) -> const Rect& {
            if (!fixed_computed[i]) {
                fixed_bounds[i] = compute_subtree_bounds(*fixed_sc[i].box, false);
                fixed_computed[i] = 1;
            }
            return fixed_bounds[i];
        };
        auto get_pos_bounds = [&](size_t j) -> const Rect& {
            if (!pos_computed[j]) {
                pos_bounds[j] = compute_subtree_bounds(*pos_sc[j].box, !pos_sc[j].is_sc);
                pos_computed[j] = 1;
            }
            return pos_bounds[j];
        };
        auto get_zero_bounds = [&](size_t j) -> const Rect& {
            if (!zero_computed[j]) {
                zero_bounds[j] = compute_subtree_bounds(*zero_pos[j].box, !zero_pos[j].is_sc);
                zero_computed[j] = 1;
            }
            return zero_bounds[j];
        };

        std::vector<bool> demoted(fixed_sc.size(), false);
        bool changed = true;
        while (changed) {
            changed = false;
            for (size_t i = 0; i < fixed_sc.size(); ++i) {
                if (demoted[i]) continue;
                const auto& fsc = fixed_sc[i];
                bool covered = false;
                for (size_t j = 0; j < pos_sc.size(); ++j) {
                    const auto& psc = pos_sc[j];
                    if (psc.z_index > fsc.z_index ||
                        (psc.z_index == fsc.z_index && psc.paint_order > fsc.paint_order)) {
                        const Rect& fr = get_fixed_bounds(i);
                        if (fr.empty()) break;
                        if (rects_overlap(fr, get_pos_bounds(j))) {
                            covered = true;
                            break;
                        }
                    }
                }
                if (!covered && fsc.z_index == 0) {
                    for (size_t j = 0; j < zero_pos.size(); ++j) {
                        const auto& zsc = zero_pos[j];
                        if (zsc.paint_order > fsc.paint_order) {
                            const Rect& fr = get_fixed_bounds(i);
                            if (fr.empty()) break;
                            if (rects_overlap(fr, get_zero_bounds(j))) {
                                covered = true;
                                break;
                            }
                        }
                    }
                }
                if (covered) {
                    demoted[i] = true;
                    changed = true;
                    const Rect fr = get_fixed_bounds(i);
                    if (fsc.z_index == 0) {
                        zero_pos.push_back(fsc);
                        zero_bounds.push_back(fr);
                        zero_computed.push_back(1);
                    } else {
                        pos_sc.push_back(fsc);
                        pos_bounds.push_back(fr);
                        pos_computed.push_back(1);
                    }
                }
            }
        }
        std::vector<ScLayer> kept_fixed;
        kept_fixed.reserve(fixed_sc.size());
        for (size_t i = 0; i < fixed_sc.size(); ++i) {
            if (!demoted[i]) kept_fixed.push_back(std::move(fixed_sc[i]));
        }
        fixed_sc = std::move(kept_fixed);
    }

    auto by_z_and_order = [](const ScLayer& a, const ScLayer& b) {
        if (a.z_index != b.z_index) return a.z_index < b.z_index;
        return a.paint_order < b.paint_order;
    };
    std::stable_sort(neg_sc.begin(), neg_sc.end(), by_z_and_order);
    std::stable_sort(zero_pos.begin(), zero_pos.end(), [](const ScLayer& a, const ScLayer& b) {
        return a.paint_order < b.paint_order;
    });
    std::stable_sort(pos_sc.begin(), pos_sc.end(), by_z_and_order);
    std::stable_sort(sticky_sc.begin(), sticky_sc.end(), by_z_and_order);
    std::stable_sort(fixed_sc.begin(), fixed_sc.end(), by_z_and_order);

    // A stacking context isolates the blending of its descendants from what is below it.
    if (!layer && !is_root) {
        auto blends = [](const std::vector<ScLayer>& v) {
            return std::any_of(v.begin(), v.end(), [](const ScLayer& sc) {
                return sc.is_sc && sc.box->style.mix_blend_mode != BlendMode::Normal;
            });
        };
        if (blends(neg_sc) || blends(zero_pos) || blends(pos_sc)) {
            layer = std::make_shared<LayerParams>();
            out.insert(out.begin() + static_cast<ptrdiff_t>(layer_at), DisplayList::push_layer_cmd(layer));
        }
    }
    if (layer) effects.push_back(layer);

    auto paint_sc_item = [&](const ScLayer& sc) {
        // CSS 2.1 §11.1.1 / CSS Transforms L1: overflow clips only apply to descendants whose
        // containing block chain passes through `box`. Do not clip `position: fixed` descendants
        // (unless `box` establishes a fixed-pos CB) or `position: absolute` descendants of a static box.
        const Position sc_pos = sc.box->style.position;
        const bool bypass_self_clip = clip && !is_fixed_cb &&
            (sc_pos == Position::Fixed || (sc_pos == Position::Absolute && st.position == Position::Static));
        if (bypass_self_clip) DisplayList::pop_clip_into(out);

        bool eff_has_clip = (sc_pos == Position::Fixed && !is_fixed_cb) ? false
                          : (bypass_self_clip ? has_clip : child_has_clip);
        Rect eff_clip = (sc_pos == Position::Fixed && !is_fixed_cb) ? Rect{}
                      : (bypass_self_clip ? clip_rect : child_clip);
        for (const auto& ce : sc.clips) {
            DisplayList::push_clip_into(out, ce.rect, ce.radii);
            intersect_clip_rect(eff_has_clip, eff_clip, ce.rect);
        }
        if (sc.is_sc) {
            paint_stacking_context(*sc.box, out, sticky_out, fixed_out, sc.opacity, now_fixed, in_sticky_layer, false, scratch, effects, sc_depth + 1, eff_has_clip, eff_clip);
        } else {
            const float iop = sc.opacity * sc.box->style.opacity;
            bool iclip = false;
            paint_box_self(*sc.box, out, iop, iclip);
            paint_normal_flow_children(*sc.box, out, iop);
            paint_box_scrollbars(*sc.box, out, iop);
            if (iclip) DisplayList::pop_clip_into(out);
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
    paint_normal_flow_children(box, out, op);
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

    // Content that leaves this list takes the effects of its ancestors along.
    auto paint_routed = [&](const LayoutBox& b, std::vector<DrawCmd>& dst, float opacity, bool fixed, bool sticky,
                            bool with_clip, Rect clip_to) {
        const size_t first = dst.size();
        for (const LayerPtr& e : effects) dst.push_back(DisplayList::push_layer_cmd(e));
        std::vector<LayerPtr> inner = effects;
        paint_stacking_context(b, dst, sticky_out, fixed_out, opacity, fixed, sticky, false, scratch, inner,
                               sc_depth + 1, with_clip, clip_to);
        for (size_t i = effects.size(); i-- > 0;) close_layer(dst, first + i);
    };

    // Sticky layers route into sticky_out (composited & clamped against scroll_y without tile invalidation)
    for (const auto& ssc : sticky_sc) {
        bool eff_has_clip = child_has_clip;
        Rect eff_clip = child_clip;
        for (const auto& ce : ssc.clips) intersect_clip_rect(eff_has_clip, eff_clip, ce.rect);
        if (eff_has_clip && eff_clip.empty()) continue;
        StickyLayer sl;
        sl.y = ssc.box->sticky;
        sl.has_clip = eff_has_clip;
        sl.clip_rect = eff_clip;
        paint_routed(*ssc.box, sl.cmds, ssc.opacity, false, true, eff_has_clip, eff_clip);
        if (!sl.cmds.empty()) sticky_out.push_back(std::move(sl));
    }

    // Viewport-anchored fixed layers route into fixed_out (outside scrollable clip)
    for (const auto& fsc : fixed_sc)
        paint_routed(*fsc.box, fixed_out, fsc.opacity, true, in_sticky_layer, false, {});
    if (layer) effects.pop_back();
}

} // namespace

// Notes which fonts the text has, so that it counts as changed when others came for the same names
static void note_fonts(std::vector<DrawCmd>& cmds, const FontEngine& fonts) {
    const DrawCmd* last = nullptr;
    for (DrawCmd& c : cmds) {
        if (c.op != DrawOp::Text) continue;
        const bool same = last && last->font_families == c.font_families && last->font_family == c.font_family && last->font_weight == c.font_weight && last->font_italic == c.font_italic;
        c.font_key = same ? last->font_key : fonts.font_cache_key(c.font_family, c.font_weight, c.font_italic, c.font_families.get());
        last = &c;
    }
}

bool visible_part(const LayoutBox& box, Rect& out) {
    CornerRadii radii;
    return box_clip_rect(box, out, radii);
}

void build_display_list(const LayoutBox* root, DisplayList& out, bool transparent_canvas, const FontEngine* fonts) {
    out.cmds.clear();
    out.sticky_layers.clear();
    out.fixed_cmds.clear();
    out.top_layers.clear();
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
    Color clear = canvas_background ? canvas_background->style.background : Color::clear();
    if (!transparent_canvas) {
        if (clear.transparent()) {
            clear = Color::white();
        } else if (clear.a < 255) {
            // Top-level canvas backdrop is opaque white (CSS Backgrounds L3 §2.11.2)
            const uint32_t a = clear.a;
            const uint32_t inv = 255u - a;
            clear = Color::rgb(
                static_cast<uint8_t>((static_cast<uint32_t>(clear.r) * a + 255u * inv + 127u) / 255u),
                static_cast<uint8_t>((static_cast<uint32_t>(clear.g) * a + 255u * inv + 127u) / 255u),
                static_cast<uint8_t>((static_cast<uint32_t>(clear.b) * a + 255u * inv + 127u) / 255u));
        }
    }
    out.clear_color = clear;
    out.content_height = std::max(root->border_box.h, root->scroll_h);

    if (canvas_background && canvas_background->style.bg.clips_to_text()) canvas_background = nullptr;
    if (canvas_background && canvas_background->style.bg) {
        // Placed in the box of the root element, painted on all of the page and what is visible below it
        constexpr float kBelow = 8192.0f;
        const Rect all{0.0f, 0.0f, std::max(root->border_box.x + root->border_box.w, root->scroll_w), out.content_height + kBelow};
        FillArea area(*root);
        area.font_size = canvas_background->style.font_size;
        paint_fill_layers(out.cmds, area, canvas_background->style.bg, canvas_background->bg_images, 1.0f, &all);
    }

    PaintScratch scratch;
    std::vector<LayerPtr> effects;
    paint_stacking_context(*root, out.cmds, out.sticky_layers, out.fixed_cmds, 1.0f, false, false, true, scratch, effects, 0);
    for (const LayoutBox* b : root->top_layer_boxes()) {
        StickyLayer layer;
        layer.fixed = b->style.position == Position::Fixed;
        paint_stacking_context(*b, layer.cmds, out.sticky_layers, out.fixed_cmds, 1.0f, layer.fixed, !layer.fixed, false, scratch, effects, 0);
        if (!layer.cmds.empty()) out.top_layers.push_back(std::move(layer));
    }
    canvas_background = nullptr;
    if (!fonts) return;
    note_fonts(out.cmds, *fonts);
    note_fonts(out.fixed_cmds, *fonts);
    for (StickyLayer& l : out.sticky_layers) note_fonts(l.cmds, *fonts);
}

} // namespace brwsr
