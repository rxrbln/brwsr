// What a GPU compositor draws above the page tiles
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/gpu_layers.h"

#include "gfx/display_index.h"
#include "gfx/sw_raster.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>

namespace brwsr {

namespace {

constexpr uint64_t kBasis = 0xcbf29ce484222325ull;
constexpr uint64_t kKeepFrames = 30; // pictures not drawn for longer are dropped, such as the steps of an animation
constexpr float kMaxSide = 8192.0f;

uint64_t mix(uint64_t h, uint64_t v) { return (h ^ v) * 0x100000001b3ull; }

uint64_t mix_f(uint64_t h, float f) {
    uint32_t bits;
    std::memcpy(&bits, &f, 4);
    return mix(h, bits);
}

bool row_clear(const uint8_t* p, size_t n) {
    size_t i = 0;
    uint64_t acc = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t v;
        std::memcpy(&v, p + i, 8);
        acc |= v;
    }
    for (; i < n; ++i) acc |= p[i];
    return acc == 0;
}

bool is_push(DrawOp op) { return op == DrawOp::PushClip || op == DrawOp::PushTransform || op == DrawOp::PushLayer; }
bool is_pop(DrawOp op) { return op == DrawOp::PopClip || op == DrawOp::PopTransform || op == DrawOp::PopLayer; }

DrawOp pop_of(DrawOp push) {
    return push == DrawOp::PushClip ? DrawOp::PopClip : push == DrawOp::PushTransform ? DrawOp::PopTransform : DrawOp::PopLayer;
}

void intersect(float c[4], float x0, float y0, float x1, float y1) {
    c[0] = std::max(c[0], x0);
    c[1] = std::max(c[1], y0);
    c[2] = std::min(c[2], x1);
    c[3] = std::min(c[3], y1);
}

// Whether a picture shows the same content, which may have moved by (dx, dy) since. Between whole pixels only
// for what does not go on moving, so that it stays sharp.
bool shows(const std::vector<Place>& was, const std::vector<Place>& now, float dx, float dy, float scale, bool moves) {
    const auto whole = [scale](float d) { return std::fabs(d * scale - std::round(d * scale)) < 1.0f / 256.0f; };
    if (was.size() != now.size() || (!moves && !(whole(dx) && whole(dy)))) return false;
    const float most = moves ? 1.0f / 32.0f : 1.0f / 1024.0f;
    for (size_t i = 0; i < was.size(); ++i) {
        const Place &a = was[i], &b = now[i];
        const float moved = a.axis == Place::X ? dx : a.axis == Place::Y ? dy : 0.0f;
        if (a.axis != b.axis || !(std::fabs(b.v - a.v - moved) <= most)) return false;
    }
    return true;
}

void anchor(const std::vector<Place>& places, float& x, float& y) {
    bool has_x = false, has_y = false;
    x = y = 0.0f;
    for (const Place& p : places) {
        if (p.axis == Place::X && !has_x) x = p.v, has_x = true;
        else if (p.axis == Place::Y && !has_y) y = p.v, has_y = true;
        if (has_x && has_y) break;
    }
}

} // namespace

// A layer of its own is drawn as pictures of its parts, when only transforms, opacity and clips that stay
// rectangles on the screen are around what is in each part.
bool GpuLayers::own_plan(const MovingLayer& l, const ViewTransform& vt, float s, const float page_clip[4],
                         std::vector<OwnPlan>& out) const {
    constexpr size_t kMaxParts = 64;
    const std::vector<DrawCmd>& cmds = l.cmds;
    const size_t n = cmds.size();
    const float zoom = std::clamp(vt.zoom, 0.2f, 6.0f);
    Planar view;
    view.v[0] = view.v[3] = zoom * s;
    view.v[4] = (vt.overscroll_x - vt.scroll_x * zoom) * s;
    view.v[5] = (l.shift(vt.scroll_y) * zoom + vt.chrome_y + vt.overscroll_y) * s;
    float clip[4];
    std::copy(page_clip, page_clip + 4, clip);
    if (l.has_clip) {
        const float x0 = (l.clip_rect.x * zoom - vt.scroll_x * zoom + vt.overscroll_x) * s;
        const float y0 = ((l.clip_rect.y - vt.scroll_y) * zoom + vt.chrome_y + vt.overscroll_y) * s;
        intersect(clip, x0, y0, x0 + l.clip_rect.w * zoom * s, y0 + l.clip_rect.h * zoom * s);
    }
    const auto moves = [&](size_t k) { return cmds[k].op == DrawOp::PushMove || cmds[k].op == DrawOp::PopMove; };
    // The command that closes the group opened at `k`, or n
    const auto close = [&](size_t k) {
        int depth = 0;
        for (size_t j = k; j < n; ++j) {
            if (is_push(cmds[j].op)) ++depth;
            else if (is_pop(cmds[j].op) && --depth == 0) return cmds[j].op == pop_of(cmds[k].op) ? j : n;
        }
        return n;
    };
    out.clear();
    size_t i = 0;
    while (i < n) {
        if (moves(i)) {
            ++i;
            continue;
        }
        if (is_pop(cmds[i].op) || out.size() >= kMaxParts) return false;
        OwnPlan p;
        std::copy(clip, clip + 4, p.clip);
        if (!is_push(cmds[i].op)) { // what is drawn as it is
            size_t j = i;
            while (j < n && !is_push(cmds[j].op) && !is_pop(cmds[j].op)) ++j;
            p.from = i;
            p.to = j;
            p.to_device = view;
            out.push_back(p);
            i = j;
            continue;
        }
        const size_t end = close(i);
        if (end >= n) return false;
        Planar m;
        size_t a = i, b = end;
        for (;;) {
            const DrawCmd& c = cmds[a];
            if (c.op == DrawOp::PushTransform) {
                if (!c.transform.affine() || !c.transform.finite()) return false;
                m = m * c.transform;
            } else if (c.op == DrawOp::PushLayer) {
                if (!c.layer) return false;
                const LayerParams& lp = *c.layer;
                if (lp.blend != BlendMode::Normal || !lp.filters.empty() || lp.composite != LayerComposite::SrcOver || lp.luminance) return false;
                p.opacity *= lp.opacity;
            } else {
                if (c.clip_geo || c.effective_radii().any()) return false;
                const Planar f = view * m;
                if (f.v[1] != 0.0f || f.v[2] != 0.0f) return false;
                const Rect r = f.bounds(c.rect);
                intersect(p.clip, r.x, r.y, r.x + r.w, r.y + r.h);
            }
            // Down into a group that is all of this one
            size_t a2 = a + 1, b2 = b;
            while (a2 < b2 && moves(a2)) ++a2;
            while (b2 > a2 && moves(b2 - 1)) --b2;
            if (a2 < b2 && is_push(cmds[a2].op) && close(a2) == b2 - 1) {
                a = a2;
                b = b2 - 1;
                continue;
            }
            break;
        }
        if (a + 1 < b) {
            p.from = a + 1;
            p.to = b;
            p.to_device = view * m;
            if (!p.to_device.finite()) return false;
            out.push_back(p);
        }
        i = end + 1;
    }
    return true;
}

const GpuLayers::Picture* GpuLayers::picture(const MovingLayer& l, const OwnPlan& p, FontEngine& fonts, float scale,
                                             int pw, int ph, float& dx, float& dy) {
    std::vector<Place> places;
    uint64_t key = mix_f(kBasis, scale);
    for (size_t i = p.from; i < p.to; ++i) key = hash_draw_cmd(key, l.cmds[i], places);
    float ax, ay;
    anchor(places, ax, ay);
    const bool moves = l.own >= OwnKind::Moves;
    for (auto [it, end] = _pictures.equal_range(key); it != end; ++it) {
        Picture& e = it->second;
        dx = ax - e.at_x;
        dy = ay - e.at_y;
        if (!shows(e.places, places, dx, dy, scale, moves)) continue;
        e.used = _frame;
        return &e;
    }

    std::vector<DrawCmd> cmds;
    cmds.reserve(p.to - p.from + 2);
    cmds.push_back(DisplayList::push_layer_cmd(std::make_shared<LayerParams>()));
    cmds.insert(cmds.end(), l.cmds.begin() + static_cast<std::ptrdiff_t>(p.from), l.cmds.begin() + static_cast<std::ptrdiff_t>(p.to));
    DisplayList::pop_layer_into(cmds);
    const DisplayIndex index(cmds);
    const GroupInfo* g = index.group_at(0);
    if (!g || g->content.empty()) return nullptr;
    const float by = 1.0f / scale;
    const Rect visible{g->content.x - by, g->content.y - by, g->content.w + 2.0f * by, g->content.h + 2.0f * by};
    if (visible.w * visible.h * scale * scale > 4.0f * static_cast<float>(pw) * static_cast<float>(ph) ||
        std::max(visible.w, visible.h) * scale + 2.0f > kMaxSide) return nullptr;

    Picture pic;
    if (!SoftwareRenderer::render_layer(cmds, index, 0, fonts, scale, visible, pic.bitmap, false) ||
        pic.bitmap.w <= 0 || pic.bitmap.h <= 0) return nullptr;
    const size_t bytes = pic.bitmap.rgba.size();
    while (!_pictures.empty() && _picture_bytes + bytes > kMaxPictureBytes) {
        auto victim = _pictures.begin();
        for (auto it = _pictures.begin(); it != _pictures.end(); ++it)
            if (it->second.used < victim->second.used) victim = it;
        if (victim->second.used == _frame) break; // all of them are in this frame
        drop(victim);
    }
    if (_picture_bytes + bytes > kMaxPictureBytes) return nullptr;
    if (!_free_ids.empty()) {
        pic.id = _free_ids.back();
        _free_ids.pop_back();
    } else {
        pic.id = _next_id++;
    }
    pic.x = pic.bitmap.x;
    pic.y = pic.bitmap.y;
    pic.w = pic.bitmap.w;
    pic.h = pic.bitmap.h;
    pic.scale = scale;
    pic.at_x = ax;
    pic.at_y = ay;
    pic.places = std::move(places);
    pic.used = _frame;
    _picture_bytes += bytes;
    ++_painted;
    dx = dy = 0.0f;
    const Picture& added = _pictures.emplace(key, std::move(pic))->second;
    _added.push_back({added.id, added.w, added.h, added.bitmap.rgba.data()});
    return &added;
}

void GpuLayers::drop(std::multimap<uint64_t, Picture>::iterator it) {
    _picture_bytes -= static_cast<size_t>(it->second.w) * static_cast<size_t>(it->second.h) * 4u;
    _dropped.push_back(it->second.id);
    _free_ids.push_back(it->second.id);
    _pictures.erase(it);
}

void GpuLayers::paint_plane(size_t index, const DisplayList& dl, const std::vector<size_t>& layers, FontEngine& fonts,
                            const ViewTransform& vt, const std::vector<DrawCmd>* chrome, int pw, int ph, float s) {
    if (_planes.size() <= index) _planes.resize(index + 1);
    Plane& plane = _planes[index];
    if (plane.w != pw || plane.h != ph) {
        plane.w = pw;
        plane.h = ph;
        plane.rgba.assign(static_cast<size_t>(pw) * static_cast<size_t>(ph) * 4u, 0);
        plane.rows = {};
        plane.key = 0;
        ++plane.version;
    }
    // What is in the layers, not only the number of the list: a new list can have the same number when
    // only what does not scroll along changed.
    uint64_t key = mix(mix(kBasis, static_cast<uint64_t>(pw)), static_cast<uint64_t>(ph));
    key = mix_f(key, s);
    key = mix_f(key, vt.chrome_y);
    if (!layers.empty()) {
        key = mix_f(key, vt.scroll_x);
        key = mix_f(key, vt.zoom);
        key = mix_f(key, vt.overscroll_x);
        key = mix_f(key, vt.overscroll_y);
    }
    for (size_t i : layers) {
        const MovingLayer& l = dl.layers[i];
        key = mix_f(mix(key, i), l.shift(vt.scroll_y));
        if (l.has_clip) key = mix_f(mix_f(key, l.clip_rect.y - vt.scroll_y), l.clip_rect.x);
        for (const DrawCmd& c : l.cmds) key = hash_draw_cmd(key, c);
    }
    if (chrome) {
        key = mix(key, 0xc4u);
        for (const DrawCmd& c : *chrome) key = hash_draw_cmd(key, c);
    }
    if (key == plane.key && plane.version != 0) return;
    plane.key = key;

    const size_t row_bytes = static_cast<size_t>(pw) * 4u;
    if (!plane.rows.empty()) {
        std::memset(plane.rgba.data() + static_cast<size_t>(plane.rows.y0) * row_bytes, 0,
                    static_cast<size_t>(plane.rows.y1 - plane.rows.y0) * row_bytes);
    }
    for (size_t i : layers) SoftwareRenderer::render_moving_layer(dl.layers[i], fonts, vt, plane.rgba.data(), pw, ph, s);
    if (chrome) SoftwareRenderer::render_window_cmds(*chrome, fonts, plane.rgba.data(), pw, ph, s);
    int y0 = 0, y1 = ph;
    while (y0 < y1 && row_clear(plane.rgba.data() + static_cast<size_t>(y0) * row_bytes, row_bytes)) ++y0;
    while (y1 > y0 && row_clear(plane.rgba.data() + static_cast<size_t>(y1 - 1) * row_bytes, row_bytes)) --y1;
    plane.rows = {y0, y1};
    ++plane.version;
}

// The step that draws a picture of one part of a layer of its own, unless it is not seen
bool GpuLayers::part_step(const MovingLayer& l, const OwnPlan& p, FontEngine& fonts, int pw, int ph, std::vector<Step>& out) {
    if (p.opacity <= 0.0f || p.clip[2] <= p.clip[0] || p.clip[3] <= p.clip[1]) return true;
    const float* f = p.to_device.v;
    const float stretch = std::max(std::hypot(f[0], f[1]), std::hypot(f[2], f[3]));
    if (!(stretch > 1e-3f)) return true;
    // What changes its size is painted at steps of half an octave, with some more pixels than shown
    float scale = l.own == OwnKind::Scales ? std::exp2(std::ceil(std::log2(stretch) * 2.0f) / 2.0f)
                                           : std::round(stretch * 64.0f) / 64.0f;
    scale = std::clamp(scale, 1.0f / 16.0f, 16.0f);
    float dx = 0.0f, dy = 0.0f;
    const Picture* pic = picture(l, p, fonts, scale, pw, ph, dx, dy);
    if (!pic) return false;
    Step st;
    st.picture = pic->id;
    st.opacity = std::min(1.0f, p.opacity);
    for (int k = 0; k < 4; ++k) st.clip[k] = static_cast<int>(k < 2 ? std::floor(p.clip[k]) : std::ceil(p.clip[k]));
    const float is = 1.0f / pic->scale;
    const float x0 = static_cast<float>(pic->x) * is + dx, y0 = static_cast<float>(pic->y) * is + dy;
    const float x1 = x0 + static_cast<float>(pic->w) * is, y1 = y0 + static_cast<float>(pic->h) * is;
    const float cx[4] = {x0, x1, x0, x1}, cy[4] = {y0, y0, y1, y1};
    for (int k = 0; k < 4; ++k) {
        st.x[k] = f[0] * cx[k] + f[2] * cy[k] + f[4];
        st.y[k] = f[1] * cx[k] + f[3] * cy[k] + f[5];
    }
    st.exact = f[1] == 0.0f && f[2] == 0.0f && std::fabs(f[0] - pic->scale) < 1e-4f && std::fabs(f[3] - pic->scale) < 1e-4f;
    if (st.exact) { // on whole pixels
        const float sx = std::round(st.x[0]) - st.x[0], sy = std::round(st.y[0]) - st.y[0];
        for (int k = 0; k < 4; ++k) st.x[k] = std::round(st.x[k] + sx), st.y[k] = std::round(st.y[k] + sy);
    }
    out.push_back(st);
    return true;
}

void GpuLayers::plan(const DisplayList& dl, FontEngine& fonts, const ViewTransform& vt,
                     const std::vector<DrawCmd>& chrome, int pw, int ph, float s) {
    ++_frame;
    _steps.clear();
    _added.clear();
    _dropped.clear();
    for (auto& [key, pic] : _pictures)
        if (!pic.bitmap.rgba.empty()) std::vector<uint8_t>().swap(pic.bitmap.rgba); // uploaded by now

    const float page_clip[4] = {0.0f, std::clamp(std::round(vt.chrome_y * s), 0.0f, static_cast<float>(ph)),
                                static_cast<float>(pw), static_cast<float>(ph)};
    std::vector<OwnPlan> parts;
    std::vector<size_t> pending; // in software, into the next plane
    size_t planes = 0;
    for (size_t i = 0; i < dl.layers.size(); ++i) {
        const MovingLayer& l = dl.layers[i];
        // A plane below it, one for what is above, and this
        if (l.own == OwnKind::None || (!pending.empty() && planes + 2 > kMaxPlanes) || !own_plan(l, vt, s, page_clip, parts)) {
            pending.push_back(i);
            continue;
        }
        std::vector<Step> drawn;
        bool ok = true;
        for (const OwnPlan& p : parts) {
            if (!part_step(l, p, fonts, pw, ph, drawn)) {
                ok = false;
                break;
            }
        }
        if (!ok) {
            pending.push_back(i);
            continue;
        }
        if (!pending.empty()) {
            paint_plane(planes, dl, pending, fonts, vt, nullptr, pw, ph, s);
            Step st;
            st.plane = static_cast<int>(planes++);
            st.clip[2] = pw;
            st.clip[3] = ph;
            _steps.push_back(st);
            pending.clear();
        }
        _steps.insert(_steps.end(), drawn.begin(), drawn.end());
    }
    paint_plane(planes, dl, pending, fonts, vt, &chrome, pw, ph, s);
    Step top;
    top.plane = static_cast<int>(planes);
    top.clip[2] = pw;
    top.clip[3] = ph;
    _steps.push_back(top);

    for (auto it = _pictures.begin(); it != _pictures.end();) {
        if (it->second.used + kKeepFrames < _frame) {
            auto next = std::next(it);
            drop(it);
            it = next;
        } else {
            ++it;
        }
    }
}

void GpuLayers::clear() {
    _steps.clear();
    _planes.clear();
    _added.clear();
    _dropped.clear();
    _free_ids.clear();
    _pictures.clear();
    _picture_bytes = 0;
    _next_id = 1;
}

} // namespace brwsr
