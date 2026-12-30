// LayoutBox tree to viewport-independent layered DisplayList painter
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/paint.h"
#include "core/str.h"

#include <algorithm>
#include <cmath>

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
    if (st.position == Position::Fixed || box.is_sticky) return true;
    // CSS 2.1 §9.9 + CSS Flexbox L1 §5.4 + CSS Grid L1 §5.4:
    // Positioned boxes OR flex/grid items with non-auto z-index establish stacking contexts.
    if (!st.z_index_auto && (st.position != Position::Static || parent_flex_or_grid)) return true;
    if (st.opacity < 1.0f || st.filter_invert) return true;
    if (st.overflow == Overflow::Hidden || st.overflow == Overflow::Scroll || st.overflow == Overflow::Auto) return true;
    if (st.has_any_transform()) return true;
    return false;
}

void paint_box_self(const LayoutBox& box, std::vector<DrawCmd>& out, float op, bool& pushed_clip) {
    const auto& st = box.style;
    op *= st.filter_opacity;
    if (op <= 0.001f) return;
    Rect bb = box.border_box;
    Rect cb = box.content_box;

    float radius = st.border_radius_pct
        ? (std::min(bb.w, bb.h) * (st.border_radius * 0.01f))
        : st.border_radius;

    if (st.visible) {
        // 1. Box shadow
        if (st.shadow.present && !st.shadow.color.transparent()) {
            Rect sr{bb.x + st.shadow.offset_x - st.shadow.spread,
                    bb.y + st.shadow.offset_y - st.shadow.spread,
                    bb.w + st.shadow.spread * 2.0f,
                    bb.h + st.shadow.spread * 2.0f};
            if (!sr.empty()) {
                DrawCmd cmd;
                cmd.op = DrawOp::ShadowRect;
                cmd.rect = sr;
                cmd.color = st.shadow.color;
                cmd.radius = (radius > 0.0f) ? std::max(0.0f, radius + st.shadow.spread) : 0.0f;
                cmd.blur = st.shadow.blur;
                cmd.opacity = op;
                out.push_back(std::move(cmd));
            }
        }

        // 2. Background color, CSS gradients, & background-image (CSS Backgrounds & Borders L3)
        if (!st.background.transparent()) {
            DisplayList::fill_rect_into(out, bb, st.background, radius, op);
        }
        if (st.bg_gradient.type != CssGradient::Type::None && st.bg_gradient.stops.size() >= 2 && !bb.empty()) {
            auto gimg = std::make_shared<Image>();
            const int gw = 64, gh = 64;
            gimg->width = gw;
            gimg->height = gh;
            gimg->rgba.resize(static_cast<size_t>(gw) * gh * 4);
            const float rad = (st.bg_gradient.angle_deg - 90.0f) * 0.0174532925f;
            const float dx = std::cos(rad), dy = std::sin(rad);
            const auto& stops = st.bg_gradient.stops;
            auto sample_stop = [&](float t) -> Color {
                t = std::clamp(t, 0.0f, 1.0f);
                if (t <= stops.front().first) return stops.front().second;
                if (t >= stops.back().first) return stops.back().second;
                for (size_t i = 0; i + 1 < stops.size(); ++i) {
                    if (t >= stops[i].first && t <= stops[i + 1].first) {
                        float span = std::max(1e-5f, stops[i + 1].first - stops[i].first);
                        float f = (t - stops[i].first) / span;
                        auto lerp8 = [f](uint8_t a, uint8_t b) {
                            return static_cast<uint8_t>(std::clamp(static_cast<int>(std::round(a + (b - a) * f)), 0, 255));
                        };
                        return {lerp8(stops[i].second.r, stops[i + 1].second.r),
                                lerp8(stops[i].second.g, stops[i + 1].second.g),
                                lerp8(stops[i].second.b, stops[i + 1].second.b),
                                lerp8(stops[i].second.a, stops[i + 1].second.a)};
                    }
                }
                return stops.back().second;
            };
            for (int y = 0; y < gh; ++y) {
                float ny = (static_cast<float>(y) + 0.5f) / static_cast<float>(gh) - 0.5f;
                for (int x = 0; x < gw; ++x) {
                    float nx = (static_cast<float>(x) + 0.5f) / static_cast<float>(gw) - 0.5f;
                    float t = (st.bg_gradient.type == CssGradient::Type::Radial)
                            ? (std::hypot(nx, ny) * 2.0f)
                            : ((nx * dx + ny * dy) + 0.5f);
                    Color c = sample_stop(t);
                    size_t idx = (static_cast<size_t>(y) * gw + static_cast<size_t>(x)) * 4;
                    gimg->rgba[idx + 0] = c.r;
                    gimg->rgba[idx + 1] = c.g;
                    gimg->rgba[idx + 2] = c.b;
                    gimg->rgba[idx + 3] = c.a;
                }
            }
            DrawCmd cmd;
            cmd.op = DrawOp::Image;
            cmd.rect = bb;
            cmd.image = std::move(gimg);
            cmd.object_fit = ObjectFit::Fill;
            cmd.opacity = op;
            cmd.radius = radius;
            cmd.filter_invert = st.filter_invert;
            cmd.filter_brightness = st.filter_brightness;
            cmd.filter_grayscale = st.filter_grayscale;
            out.push_back(std::move(cmd));
        }
        if (box.bg_image && box.bg_image->valid() && !bb.empty()) {
            if (st.bg_size == BgSize::Cover || st.bg_size == BgSize::Contain) {
                DrawCmd cmd;
                cmd.op = DrawOp::Image;
                cmd.rect = bb;
                cmd.image = box.bg_image;
                cmd.object_fit = (st.bg_size == BgSize::Cover) ? ObjectFit::Cover : ObjectFit::Contain;
                cmd.opacity = op;
                cmd.radius = radius;
                cmd.filter_invert = st.filter_invert;
                cmd.filter_brightness = st.filter_brightness;
                cmd.filter_grayscale = st.filter_grayscale;
                out.push_back(std::move(cmd));
            } else {
                float iw = static_cast<float>(box.bg_image->width);
                float ih = static_cast<float>(box.bg_image->height);
                if (st.bg_size == BgSize::Explicit) {
                    bool has_w = !st.bg_size_w.is_auto();
                    bool has_h = !st.bg_size_h.is_auto();
                    float rw = has_w ? st.bg_size_w.resolve(bb.w, st.font_size, 16.0f, bb.w, bb.h) : 0.0f;
                    float rh = has_h ? st.bg_size_h.resolve(bb.h, st.font_size, 16.0f, bb.w, bb.h) : 0.0f;
                    if (has_w && has_h) { iw = rw; ih = rh; }
                    else if (has_w && iw > 0.0f) { ih = rw * (ih / iw); iw = rw; }
                    else if (has_h && ih > 0.0f) { iw = rh * (iw / ih); ih = rh; }
                }
                if (iw >= 1.0f && ih >= 1.0f) {
                    auto resolve_pos = [&](const Length& l, float box_d, float img_d) -> float {
                        if (l.unit == Length::Unit::Percent) return (box_d - img_d) * (l.value * 0.01f);
                        return l.resolve(box_d, st.font_size, 16.0f, bb.w, bb.h);
                    };
                    float px = resolve_pos(st.bg_pos_x, bb.w, iw);
                    float py = resolve_pos(st.bg_pos_y, bb.h, ih);

                    DisplayList::push_clip_into(out, bb, radius);
                    if (st.bg_repeat == BgRepeat::NoRepeat) {
                        DrawCmd cmd;
                        cmd.op = DrawOp::Image;
                        cmd.rect = {bb.x + px, bb.y + py, iw, ih};
                        cmd.image = box.bg_image;
                        cmd.opacity = op;
                        cmd.radius = 0.0f;
                        cmd.filter_invert = st.filter_invert;
                        cmd.filter_brightness = st.filter_brightness;
                        cmd.filter_grayscale = st.filter_grayscale;
                        out.push_back(std::move(cmd));
                    } else {
                        bool rx = (st.bg_repeat == BgRepeat::Repeat || st.bg_repeat == BgRepeat::RepeatX);
                        bool ry = (st.bg_repeat == BgRepeat::Repeat || st.bg_repeat == BgRepeat::RepeatY);
                        float sx = rx ? (px - std::ceil(px / iw) * iw) : px;
                        float sy = ry ? (py - std::ceil(py / ih) * ih) : py;
                        int count = 0;
                        for (float y = sy; y < bb.h && count < 64; y += ih) {
                            for (float x = sx; x < bb.w && count < 64; x += iw) {
                                DrawCmd cmd;
                                cmd.op = DrawOp::Image;
                                cmd.rect = {bb.x + x, bb.y + y, iw, ih};
                                cmd.image = box.bg_image;
                                cmd.opacity = op;
                                cmd.filter_invert = st.filter_invert;
                                cmd.filter_brightness = st.filter_brightness;
                                cmd.filter_grayscale = st.filter_grayscale;
                                out.push_back(std::move(cmd));
                                ++count;
                                if (!rx) break;
                            }
                            if (!ry) break;
                        }
                    }
                    DisplayList::pop_clip_into(out);
                }
            }
        }

        // 3. Borders
        if (st.border_top > 0 || st.border_right > 0 || st.border_bottom > 0 || st.border_left > 0) {
            DrawCmd cmd;
            cmd.op = DrawOp::BorderRect;
            cmd.rect = bb;
            cmd.radius = radius;
            cmd.opacity = op;
            cmd.bt = st.border_top; cmd.br = st.border_right;
            cmd.bb = st.border_bottom; cmd.bl = st.border_left;
            cmd.ct = st.border_top_color; cmd.cr = st.border_right_color;
            cmd.cb = st.border_bottom_color; cmd.cl = st.border_left_color;
            cmd.border_style = st.border_style;
            out.push_back(std::move(cmd));
        }
    }

    // 4. Optional clipping (clip to padding box so children never overwrite borders; preserve inner border-radius)
    bool is_form_clip = (box.node && box.node->is_element() &&
                         (box.node->tag == "input" || box.node->tag == "textarea" || box.node->tag == "select"));
    bool has_overflow_clip = (st.overflow != Overflow::Visible ||
                              st.overflow_x != Overflow::Visible ||
                              st.overflow_y != Overflow::Visible);
    pushed_clip = is_form_clip || has_overflow_clip;
    if (pushed_clip) {
        Rect pb{bb.x + st.border_left,
                bb.y + st.border_top,
                std::max(0.0f, bb.w - st.border_left - st.border_right),
                std::max(0.0f, bb.h - st.border_top - st.border_bottom)};
        float min_bw = std::min({st.border_top, st.border_right, st.border_bottom, st.border_left});
        float clip_radius = std::max(0.0f, radius - min_bw);
        DisplayList::push_clip_into(out, pb, clip_radius);
    }

    // 5. Image / inline SVG payload
    if (st.visible && box.image && box.image->valid()) {
        DrawCmd cmd;
        cmd.op = DrawOp::Image;
        cmd.rect = cb;
        cmd.image = box.image;
        cmd.object_fit = st.object_fit;
        cmd.opacity = op;
        cmd.radius = st.border_radius_pct
            ? (std::min(cb.w, cb.h) * (st.border_radius * 0.01f))
            : std::max(0.0f, radius - std::max({st.border_top, st.border_right, st.border_bottom, st.border_left}));
        cmd.filter_invert = st.filter_invert;
        cmd.filter_brightness = st.filter_brightness;
        cmd.filter_grayscale = st.filter_grayscale;
        out.push_back(std::move(cmd));
    }

    // 5b. Native form control indicators (checked checkbox/radio, select chevron)
    if (st.visible && box.node && box.node->is_element()) {
        if (box.node->tag == "input" && box.node->is_checked()) {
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
        } else if (box.node->tag == "select" && bb.w > 20.0f) {
            float sx = bb.x + bb.w - 14.0f;
            float sy = bb.y + bb.h * 0.5f - 2.0f;
            DisplayList::fill_rect_into(out, {sx, sy, 8.0f, 1.5f}, Color::rgb(71, 85, 105), 0.5f, op);
            DisplayList::fill_rect_into(out, {sx + 1.5f, sy + 2.0f, 5.0f, 1.5f}, Color::rgb(71, 85, 105), 0.5f, op);
            DisplayList::fill_rect_into(out, {sx + 3.0f, sy + 4.0f, 2.0f, 1.5f}, Color::rgb(71, 85, 105), 0.5f, op);
        }
    }

    // 6. Inline text runs
    for (const auto& run : box.inline_runs) {
        if (!run.visible) continue;
        Rect rr = run.rect;
        if (!run.background.transparent()) {
            DisplayList::fill_rect_into(out, rr, run.background, run.border_radius, op);
        }
        DrawCmd cmd;
        cmd.op = DrawOp::Text;
        cmd.rect = {rr.x + run.pad_x, rr.y + run.pad_y, rr.w - run.pad_x * 2.0f, rr.h - run.pad_y * 2.0f};
        cmd.text = run.text;
        cmd.color = run.color;
        cmd.font_size = run.font_size;
        cmd.font_weight = run.font_weight;
        cmd.font_italic = run.font_italic;
        cmd.font_family = run.font_family;
        cmd.letter_spacing = run.letter_spacing;
        cmd.underline = run.underline;
        cmd.line_through = run.line_through;
        cmd.opacity = op;
        out.push_back(std::move(cmd));
    }

    // 7. Focused text input / textarea caret
    if (st.visible && box.has_caret) {
        DisplayList::fill_rect_into(out, box.caret_rect, st.color, 0.0f, op);
    }

    // 8. Built-in <video controls> / <audio controls> overlay bar
    if (st.visible && box.node && box.node->is_element() &&
        (box.node->tag == "video" || box.node->tag == "audio") &&
        box.node->has_attr("controls") && bb.w >= 80.0f && bb.h >= 24.0f) {
        const auto& mui = box.node->media_ui;
        const float bar_h = (box.node->tag == "audio") ? bb.h : std::min(34.0f, bb.h);
        const float bar_y = bb.y + bb.h - bar_h;
        DisplayList::fill_rect_into(out, {bb.x, bar_y, bb.w, bar_h}, Color::rgba(15, 23, 42, 215),
                                    (box.node->tag == "audio") ? radius : 0.0f, op);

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

struct ScLayer {
    const LayoutBox* box = nullptr;
    float opacity = 1.0f;
    int   z_index = 0;
    uint32_t dom_order = 0;
    bool  is_sc = false;
};

void paint_stacking_context(const LayoutBox& box, std::vector<DrawCmd>& target,
                            std::vector<StickyLayer>& sticky_out,
                            std::vector<DrawCmd>& fixed_out, float inherited_opacity,
                            bool in_fixed_layer, bool in_sticky_layer, bool is_root,
                            bool has_clip = false, Rect clip_rect = {});

void collect_sc_layers(const LayoutBox& parent, float inherited_opacity, bool in_fixed_layer,
                       bool in_sticky_layer, bool parent_is_root_sc,
                       std::vector<ScLayer>& neg_sc, std::vector<ScLayer>& zero_pos,
                       std::vector<ScLayer>& pos_sc, std::vector<ScLayer>& sticky_sc,
                       std::vector<ScLayer>& fixed_sc) {
    std::vector<const LayoutBox*> ordered;
    ordered.reserve(parent.children.size());
    for (const auto& ch : parent.children) ordered.push_back(ch.get());
    std::stable_sort(ordered.begin(), ordered.end(), [](const LayoutBox* a, const LayoutBox* b) {
        return a->dom_order < b->dom_order;
    });

    const bool pfg = is_flex_or_grid_container(parent);
    for (const LayoutBox* ch : ordered) {
        const auto& cst = ch->style;
        if (cst.visually_hidden) continue;
        const float op = inherited_opacity * cst.opacity;
        if (op <= 0.0f) continue;

        if (!in_fixed_layer && parent_is_root_sc && cst.position == Position::Fixed) {
            fixed_sc.push_back({ch, inherited_opacity, cst.z_index, ch->dom_order, true});
            continue;
        }
        if (!in_fixed_layer && !in_sticky_layer && ch->is_sticky) {
            sticky_sc.push_back({ch, inherited_opacity, cst.z_index_auto ? 0 : cst.z_index, ch->dom_order, true});
            continue;
        }
        if (establishes_stacking_context(*ch, false, pfg)) {
            int z = cst.z_index_auto ? 0 : cst.z_index;
            ScLayer item{ch, inherited_opacity, z, ch->dom_order, true};
            if (z < 0) neg_sc.push_back(item);
            else if (z > 0) pos_sc.push_back(item);
            else zero_pos.push_back(item);
            continue;
        }
        if (cst.position != Position::Static) {
            zero_pos.push_back({ch, inherited_opacity, 0, ch->dom_order, false});
        }
        // Non-stacking-context boxes propagate positioned / z-indexed descendants to enclosing stacking context
        collect_sc_layers(*ch, op, in_fixed_layer, in_sticky_layer, parent_is_root_sc,
                          neg_sc, zero_pos, pos_sc, sticky_sc, fixed_sc);
    }
}

void paint_normal_flow_children(const LayoutBox& parent, std::vector<DrawCmd>& out, float inherited_opacity) {
    std::vector<const LayoutBox*> ordered;
    ordered.reserve(parent.children.size());
    for (const auto& ch : parent.children) ordered.push_back(ch.get());
    std::stable_sort(ordered.begin(), ordered.end(), [](const LayoutBox* a, const LayoutBox* b) {
        return a->dom_order < b->dom_order;
    });

    const bool pfg = is_flex_or_grid_container(parent);
    for (const LayoutBox* ch : ordered) {
        const auto& cst = ch->style;
        if (cst.visually_hidden) continue;
        const float op = inherited_opacity * cst.opacity;
        if (op <= 0.0f) continue;
        if (cst.position != Position::Static || establishes_stacking_context(*ch, false, pfg)) continue;
        bool clip = false;
        paint_box_self(*ch, out, op, clip);
        paint_normal_flow_children(*ch, out, op);
        if (clip) DisplayList::pop_clip_into(out);
    }
}

void paint_stacking_context(const LayoutBox& box, std::vector<DrawCmd>& target,
                            std::vector<StickyLayer>& sticky_out,
                            std::vector<DrawCmd>& fixed_out, float inherited_opacity,
                            bool in_fixed_layer, bool in_sticky_layer, bool is_root,
                            bool has_clip, Rect clip_rect) {
    const auto& st = box.style;
    if (st.visually_hidden) return;
    const float op = inherited_opacity * st.opacity;
    if (op <= 0.0f) return;

    const bool enter_fixed = (!in_fixed_layer && is_root && st.position == Position::Fixed);
    std::vector<DrawCmd>& out = enter_fixed ? fixed_out : target;
    const bool now_fixed = in_fixed_layer || enter_fixed;

    float xform_m[6];
    const bool pushed_transform =
        st.compute_transform_matrix(box.border_box.x, box.border_box.y,
                                    box.border_box.w, box.border_box.h, xform_m) &&
        !ComputedStyle::is_pure_translation(xform_m);
    if (pushed_transform) {
        DisplayList::push_transform_into(out, xform_m, box.border_box);
    }

    bool clip = false;
    paint_box_self(box, out, op, clip);

    bool child_has_clip = has_clip;
    Rect child_clip = clip_rect;
    if (clip) {
        if (!child_has_clip) {
            child_has_clip = true;
            child_clip = box.border_box;
        } else {
            float x0 = std::max(child_clip.x, box.border_box.x);
            float y0 = std::max(child_clip.y, box.border_box.y);
            float x1 = std::min(child_clip.x + child_clip.w, box.border_box.x + box.border_box.w);
            float y1 = std::min(child_clip.y + child_clip.h, box.border_box.y + box.border_box.h);
            child_clip = {x0, y0, std::max(0.0f, x1 - x0), std::max(0.0f, y1 - y0)};
        }
    }

    std::vector<ScLayer> neg_sc, zero_pos, pos_sc, sticky_sc, fixed_sc;
    collect_sc_layers(box, op, now_fixed, in_sticky_layer, is_root,
                      neg_sc, zero_pos, pos_sc, sticky_sc, fixed_sc);

    auto by_z_and_order = [](const ScLayer& a, const ScLayer& b) {
        if (a.z_index != b.z_index) return a.z_index < b.z_index;
        return a.dom_order < b.dom_order;
    };
    std::stable_sort(neg_sc.begin(), neg_sc.end(), by_z_and_order);
    std::stable_sort(zero_pos.begin(), zero_pos.end(), [](const ScLayer& a, const ScLayer& b) {
        return a.dom_order < b.dom_order;
    });
    std::stable_sort(pos_sc.begin(), pos_sc.end(), by_z_and_order);
    std::stable_sort(sticky_sc.begin(), sticky_sc.end(), by_z_and_order);
    std::stable_sort(fixed_sc.begin(), fixed_sc.end(), by_z_and_order);

    // CSS 2.1 Appendix E painting order:
    // (1) Negative z-index stacking contexts
    for (const auto& sc : neg_sc)
        paint_stacking_context(*sc.box, out, sticky_out, fixed_out, sc.opacity, now_fixed, in_sticky_layer, false, child_has_clip, child_clip);
    // (2) Non-positioned normal flow descendants in DOM order
    paint_normal_flow_children(box, out, op);
    // (3) Positioned z-index: auto / 0 boxes and z-index: 0 stacking contexts in DOM order
    for (const auto& item : zero_pos) {
        if (item.is_sc) {
            paint_stacking_context(*item.box, out, sticky_out, fixed_out, item.opacity, now_fixed, in_sticky_layer, false, child_has_clip, child_clip);
        } else {
            const float iop = item.opacity * item.box->style.opacity;
            bool iclip = false;
            paint_box_self(*item.box, out, iop, iclip);
            paint_normal_flow_children(*item.box, out, iop);
            if (iclip) DisplayList::pop_clip_into(out);
        }
    }
    // (4) Positive z-index stacking contexts
    for (const auto& sc : pos_sc)
        paint_stacking_context(*sc.box, out, sticky_out, fixed_out, sc.opacity, now_fixed, in_sticky_layer, false, child_has_clip, child_clip);

    if (clip) DisplayList::pop_clip_into(out);
    if (pushed_transform) DisplayList::pop_transform_into(out);

    // Sticky layers route into sticky_out (composited & clamped against scroll_y without tile invalidation)
    for (const auto& ssc : sticky_sc) {
        if (child_has_clip && child_clip.empty()) continue;
        StickyLayer sl;
        sl.orig_y = ssc.box->border_box.y;
        sl.sticky_top = ssc.box->sticky_top;
        sl.min_y = ssc.box->sticky_min_y;
        sl.max_y = ssc.box->sticky_max_y;
        sl.has_clip = child_has_clip;
        sl.clip_rect = child_clip;
        paint_stacking_context(*ssc.box, sl.cmds, sticky_out, fixed_out, ssc.opacity, false, true, false, child_has_clip, child_clip);
        if (!sl.cmds.empty()) sticky_out.push_back(std::move(sl));
    }

    // Viewport-anchored fixed layers route into fixed_out (outside scrollable clip)
    for (const auto& fsc : fixed_sc)
        paint_stacking_context(*fsc.box, fixed_out, sticky_out, fixed_out, fsc.opacity, true, in_sticky_layer, false, false, {});
    (void)is_root;
}

} // namespace

void build_display_list(const LayoutBox* root, DisplayList& out) {
    out.cmds.clear();
    out.sticky_layers.clear();
    out.fixed_cmds.clear();
    ++out.generation;
    if (!root) {
        out.content_height = 0.0f;
        return;
    }

    Color clear = root->style.background;
    if (clear.transparent()) {
        for (const auto& ch : root->children) {
            if (ch->node && ch->node->tag == "body" && !ch->style.background.transparent()) {
                clear = ch->style.background;
                break;
            }
        }
    }
    if (clear.transparent()) clear = Color::white();
    out.clear_color = clear;
    out.content_height = root->border_box.h;

    paint_stacking_context(*root, out.cmds, out.sticky_layers, out.fixed_cmds, 1.0f, false, false, true);
}

} // namespace brwsr
