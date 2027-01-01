// Boxes in 3D space: their matrices and the order in which they are painted (CSS Transforms 2)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "layout/space3d.h"

#include <algorithm>
#include <cmath>

namespace brwsr {

namespace {

// The box of the element around. Those in between have no node, or the one of their parent.
const LayoutBox* box_around(const LayoutBox& b) {
    const LayoutBox* p = b.parent;
    while (p && p->parent && (!p->node || p->node == p->parent->node)) p = p->parent;
    return p;
}

Mat4 perspective_of(const LayoutBox& b) {
    const Rect& r = b.border_box;
    return b.style->perspective_matrix(r.x, r.y, r.w, r.h);
}

using Shape = std::vector<std::pair<float, float>>;

float area(const Shape& s) {
    float sum = 0.0f;
    for (size_t i = 0; i < s.size(); ++i) {
        const auto &p = s[i], &q = s[(i + 1) % s.size()];
        sum += p.first * q.second - q.first * p.second;
    }
    return sum * 0.5f;
}

// What two convex shapes have in common
Shape overlap(Shape a, const Shape& b) {
    const float turn = area(b) < 0.0f ? -1.0f : 1.0f;
    for (size_t i = 0; i < b.size() && !a.empty(); ++i) {
        const auto &p = b[i], &q = b[(i + 1) % b.size()];
        auto side = [&](const std::pair<float, float>& v) {
            return turn * ((q.first - p.first) * (v.second - p.second) - (q.second - p.second) * (v.first - p.first));
        };
        Shape out;
        for (size_t k = 0; k < a.size(); ++k) {
            const auto &u = a[k], &v = a[(k + 1) % a.size()];
            const float su = side(u), sv = side(v);
            if (su >= 0.0f) out.push_back(u);
            if ((su >= 0.0f) == (sv >= 0.0f)) continue;
            const float t = su / (su - sv);
            out.emplace_back(u.first + (v.first - u.first) * t, u.second + (v.second - u.second) * t);
        }
        a = std::move(out);
    }
    return a;
}

struct Seen {
    Shape shape;
    Rect  bounds;
    Planar back; // from the screen to the plane
    const Mat4* m = nullptr;

    // Larger is nearer. The plane is seen at this point.
    double depth(float x, float y) const {
        float u = x, v = y;
        if (!back.map(u, v)) return 0.0;
        const auto& k = m->m;
        return (k[2][0] * u + k[2][1] * v + k[2][3]) / std::max(1e-6, k[3][0] * u + k[3][1] * v + k[3][3]);
    }
};

// Puts planes behind those which cover them; otherwise they stay as they are
void sort_by_depth(std::vector<Plane3d>& planes) {
    const size_t n = planes.size();
    std::vector<Seen> seen(n);
    for (size_t i = 0; i < n; ++i) {
        const Planar to(planes[i].m);
        seen[i].m = &planes[i].m;
        if (!to.invert(seen[i].back)) continue; // seen from the side
        seen[i].shape = to.map_quad(planes[i].box->border_box);
        seen[i].bounds = to.bounds(planes[i].box->border_box);
    }
    std::vector<std::vector<size_t>> covers(n); // those which come later
    std::vector<size_t> below(n, 0);
    for (size_t i = 0; i < n; ++i) for (size_t k = i + 1; k < n; ++k) {
        const Rect &a = seen[i].bounds, &b = seen[k].bounds;
        if (a.empty() || b.empty() || a.x >= b.x + b.w || b.x >= a.x + a.w || a.y >= b.y + b.h || b.y >= a.y + a.h) continue;
        const Shape both = overlap(seen[i].shape, seen[k].shape);
        if (both.size() < 3 || std::fabs(area(both)) < 0.01f) continue;
        float x = 0.0f, y = 0.0f;
        for (const auto& p : both) {
            x += p.first / static_cast<float>(both.size());
            y += p.second / static_cast<float>(both.size());
        }
        const double da = seen[i].depth(x, y), db = seen[k].depth(x, y);
        const bool first = da <= db + 1e-3 * std::max(1.0, std::fabs(db)); // the order of the document in the same plane
        covers[first ? i : k].push_back(first ? k : i);
        ++below[first ? k : i];
    }
    std::vector<Plane3d> out;
    std::vector<bool> done(n, false);
    while (out.size() < n) {
        size_t next = n;
        for (size_t i = 0; i < n && (next == n || below[next] > 0); ++i)
            if (!done[i] && (next == n || below[i] < below[next])) next = i; // in a circle the one below the fewest
        done[next] = true;
        out.push_back(planes[next]);
        for (const size_t k : covers[next]) if (below[k] > 0) --below[k];
    }
    planes = std::move(out);
}

} // namespace

bool is_plane(const LayoutBox& b) {
    if (!b.style->has_any_transform() && !b.style->makes_3d_space() && !b.style->backface_hidden) return false;
    const LayoutBox* p = box_around(b);
    return p && p->style->shares_3d_space();
}

bool has_3d_context(const LayoutBox& b) {
    return b.style->has_any_transform() || b.style->makes_3d_space() || is_plane(b);
}

Mat4 box_matrix(const LayoutBox& b) {
    Mat4 m;
    if (b.style->has_any_transform()) {
        const Rect& r = b.border_box;
        m = b.style->transform_matrix(r.x, r.y, r.w, r.h);
        if (ComputedStyle::is_pure_translation(m)) m = {};
    }
    if (const LayoutBox* p = box_around(b); p && p->style->perspective >= 0.0f) m = perspective_of(*p) * m;
    return m;
}

std::vector<Plane3d> planes_of(const LayoutBox& root) {
    std::vector<Plane3d> out;
    struct Item { const LayoutBox* box; Mat4 m; PlanePart part; }; // None: with those inside
    std::vector<Item> work{{&root, box_matrix(root), PlanePart::None}};
    while (!work.empty()) {
        const Item it = work.back();
        work.pop_back();
        if (it.part != PlanePart::None || !it.box->style->shares_3d_space()) {
            if (!it.box->style->visually_hidden && !(it.box->style->backface_hidden && it.m.shows_back()))
                out.push_back({it.box, it.m, it.part == PlanePart::None ? PlanePart::Whole : it.part});
            continue;
        }
        std::vector<const LayoutBox*> inner, look{it.box};
        while (!look.empty()) {
            const LayoutBox* b = look.back();
            look.pop_back();
            for (const auto& ch : b->children) {
                if (is_plane(*ch)) inner.push_back(ch.get());
                else if (!ch->node || ch->node == it.box->node) look.push_back(ch.get());
            }
        }
        auto z = [](const LayoutBox* b) { return b->style->z_index_auto ? 0 : b->style->z_index; };
        std::sort(inner.begin(), inner.end(), [&](const LayoutBox* a, const LayoutBox* b) { return z(a) != z(b) ? z(a) < z(b) : a->dom_order < b->dom_order; });
        const bool divided = !inner.empty() && z(inner.front()) < 0;
        bool placed = !divided;
        for (size_t i = inner.size(); i-- > 0;) {
            if (!placed && z(inner[i]) < 0) {
                work.push_back({it.box, it.m, PlanePart::Content});
                placed = true;
            }
            work.push_back({inner[i], it.m * box_matrix(*inner[i]), PlanePart::None});
        }
        work.push_back({it.box, it.m, divided ? PlanePart::Background : PlanePart::Whole});
    }
    sort_by_depth(out);
    return out;
}

Planar page_mapping(const LayoutBox& b) {
    Mat4 m = box_matrix(b);
    const LayoutBox* at = &b;
    while (const LayoutBox* p = box_around(*at)) {
        if (!is_plane(*at)) m = m.flattened();
        m = box_matrix(*p) * m;
        at = p;
    }
    return Planar(m);
}

} // namespace brwsr
