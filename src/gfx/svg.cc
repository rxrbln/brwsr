// Dependency-free SVG 1.1/2 vector path & shape rasterizer (4x oversampled AA)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/svg.h"
#include "abi/utf8.h"
#include "core/str.h"
#include "css/css.h"
#include "html/parser.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace brwsr {

namespace {

constexpr float kSvgPi = 3.14159265358979323846f;

struct Mat2D {
    float a = 1, b = 0, c = 0, d = 1, e = 0, f = 0;

    std::pair<float, float> apply(float x, float y) const {
        return {a * x + c * y + e, b * x + d * y + f};
    }

    Mat2D mul(const Mat2D& o) const {
        return {
            a * o.a + c * o.b, b * o.a + d * o.b,
            a * o.c + c * o.d, b * o.c + d * o.d,
            a * o.e + c * o.f + e, b * o.e + d * o.f + f
        };
    }

    float scale_factor() const {
        return std::sqrt(std::fabs(a * d - b * c));
    }

    bool invert(Mat2D& out) const {
        float det = a * d - b * c;
        if (std::fabs(det) < 1e-12f) return false;
        float inv_det = 1.0f / det;
        out = {
             d * inv_det, -b * inv_det,
            -c * inv_det,  a * inv_det,
            (c * f - d * e) * inv_det,
            (b * e - a * f) * inv_det
        };
        return true;
    }
};

struct Subpath {
    std::vector<std::pair<float, float>> pts;
    bool closed = false;
};

enum class LineCap : uint8_t { Butt, Round, Square };

struct GradientStop {
    float offset = 0.0f;
    Color color = Color::black();
};

struct ResolvedGradient {
    enum class Type : uint8_t { Linear, Radial };
    enum class Spread : uint8_t { Pad, Reflect, Repeat };
    Type type = Type::Linear;
    Spread spread = Spread::Pad;
    Mat2D px_to_grad;
    float x1 = 0.0f, y1 = 0.0f, dx = 1.0f, dy = 0.0f, inv_len2 = 1.0f;
    bool linear_degenerate = false;
    float cx = 0.5f, cy = 0.5f, r = 0.5f, fx = 0.5f, fy = 0.5f;
    float ex = 0.0f, ey = 0.0f, radial_A = 0.25f;
    bool radial_degenerate = false;
    std::vector<GradientStop> stops;

    Color sample(float px, float py) const {
        if (stops.empty()) return Color::clear();
        if (stops.size() == 1) return stops[0].color;
        auto [gx, gy] = px_to_grad.apply(px, py);
        float t = 0.0f;
        if (type == Type::Linear) {
            if (linear_degenerate) return stops.back().color;
            t = ((gx - x1) * dx + (gy - y1) * dy) * inv_len2;
        } else {
            if (radial_degenerate) return stops.back().color;
            float rx_ = gx - fx;
            float ry_ = gy - fy;
            float d_dot_e = rx_ * ex + ry_ * ey;
            float d2 = rx_ * rx_ + ry_ * ry_;
            float disc = std::max(0.0f, d_dot_e * d_dot_e + radial_A * d2);
            t = (-d_dot_e + std::sqrt(disc)) / radial_A;
        }

        if (spread == Spread::Pad) {
            t = std::clamp(t, 0.0f, 1.0f);
        } else if (spread == Spread::Repeat) {
            t = t - std::floor(t);
        } else {
            float f = std::fmod(std::fabs(t), 2.0f);
            t = (f > 1.0f) ? (2.0f - f) : f;
        }

        if (t <= stops.front().offset) return stops.front().color;
        if (t >= stops.back().offset) return stops.back().color;
        for (size_t i = 0; i + 1 < stops.size(); ++i) {
            if (t >= stops[i].offset && t <= stops[i + 1].offset) {
                float span = stops[i + 1].offset - stops[i].offset;
                if (span < 1e-6f) return stops[i + 1].color;
                float f = (t - stops[i].offset) / span;
                const Color& c0 = stops[i].color;
                const Color& c1 = stops[i + 1].color;
                float a0 = static_cast<float>(c0.a);
                float a1 = static_cast<float>(c1.a);
                float a = a0 + (a1 - a0) * f;
                if (a < 0.5f) return Color::clear();
                if (c0.a == c1.a) {
                    return {
                        clamp_u8(static_cast<float>(c0.r) + (static_cast<float>(c1.r) - static_cast<float>(c0.r)) * f),
                        clamp_u8(static_cast<float>(c0.g) + (static_cast<float>(c1.g) - static_cast<float>(c0.g)) * f),
                        clamp_u8(static_cast<float>(c0.b) + (static_cast<float>(c1.b) - static_cast<float>(c0.b)) * f),
                        clamp_u8(a)
                    };
                }
                float w0 = a0 * (1.0f - f);
                float w1 = a1 * f;
                float inv_a = 1.0f / a;
                return {
                    clamp_u8((static_cast<float>(c0.r) * w0 + static_cast<float>(c1.r) * w1) * inv_a),
                    clamp_u8((static_cast<float>(c0.g) * w0 + static_cast<float>(c1.g) * w1) * inv_a),
                    clamp_u8((static_cast<float>(c0.b) * w0 + static_cast<float>(c1.b) * w1) * inv_a),
                    clamp_u8(a)
                };
            }
        }
        return stops.back().color;
    }
};

struct SvgStyle {
    Color current_color = Color::black();
    Color fill = Color::black();
    const Node* fill_grad = nullptr;
    bool  has_fill = true;
    bool  fill_is_current = true;
    float fill_opacity = 1.0f;
    bool  evenodd = false;
    Color stroke = Color::clear();
    const Node* stroke_grad = nullptr;
    bool  has_stroke = false;
    bool  stroke_is_current = false;
    float stroke_w = 1.0f;
    float stroke_opacity = 1.0f;
    LineCap line_cap = LineCap::Butt;
    bool  round_join = false;
    std::vector<float> stroke_dasharray;
    float stroke_dashoffset = 0.0f;
    float opacity = 1.0f;
    bool  visible = true;
};

struct SvgContext {
    const Node* svg_root = nullptr;
    const Node* doc_root = nullptr;
    FontEngine* fonts = nullptr;
    float vb_w = 24.0f;
    float vb_h = 24.0f;
    std::vector<Stylesheet> sheets;
    std::unordered_map<std::string, const Node*, StringViewHash, StringViewEq> id_map;

    void index_tree(const Node* n, bool collect_styles) {
        if (!n) return;
        if (n->is_element()) {
            std::string_view id = n->id_attr();
            if (!id.empty() && id_map.find(id) == id_map.end()) {
                id_map.emplace(std::string(id), n);
            }
            if (collect_styles && n->tag == "style") {
                std::string css = n->text_content();
                if (!css.empty()) sheets.push_back(parse_css(css));
            }
        }
        for (const auto& ch : n->children) index_tree(ch.get(), collect_styles);
    }

    const Node* find_by_id(std::string_view id) {
        if (id.empty()) return nullptr;
        if (auto it = id_map.find(id); it != id_map.end()) return it->second;
        // O(1) document-level ID lookup via Document::_id_map instead of O(N_DOM) re-indexing per <svg>.
        if (svg_root && svg_root->owner_doc) {
            return svg_root->owner_doc->get_element_by_id(id);
        }
        if (doc_root && doc_root != svg_root) {
            // Detached synthetic subtree without owner_doc: lazily index once
            index_tree(doc_root, false);
            doc_root = svg_root;
            if (auto it = id_map.find(id); it != id_map.end()) return it->second;
        }
        return nullptr;
    }
};

struct Edge {
    float x0, y0, y1, dx_dy;
    int dir;
};

void blend_px(uint8_t* dst, Color c, uint8_t sa) {
    if (sa == 0) return;
    if (sa == 255 && dst[3] == 255) {
        dst[0] = c.r; dst[1] = c.g; dst[2] = c.b; dst[3] = 255;
        return;
    }
    uint32_t a = sa, da = dst[3];
    uint32_t out_a = a + ((da * (255u - a) + 127u) / 255u);
    if (out_a == 0) return;
    uint32_t inv = 255u - a;
    dst[0] = static_cast<uint8_t>((c.r * a * 255u + dst[0] * da * inv + out_a * 127u) / (out_a * 255u));
    dst[1] = static_cast<uint8_t>((c.g * a * 255u + dst[1] * da * inv + out_a * 127u) / (out_a * 255u));
    dst[2] = static_cast<uint8_t>((c.b * a * 255u + dst[2] * da * inv + out_a * 127u) / (out_a * 255u));
    dst[3] = static_cast<uint8_t>(std::min(255u, out_a));
}

void composite_layer_rect(uint8_t* dst_rgba, int dst_w, int dst_h,
                          int off_x, int off_y,
                          const uint8_t* src_rgba, int src_w, int src_h,
                          float opacity, const uint8_t* mask_rgba = nullptr) {
    float eff = std::clamp(opacity, 0.0f, 1.0f);
    if (eff <= 0.001f || src_w <= 0 || src_h <= 0) return;
    const uint32_t op_u8 = clamp_u8(eff * 255.0f);
    if (op_u8 == 0) return;
    const int y0 = std::max(0, -off_y);
    const int y1 = std::min(src_h, dst_h - off_y);
    const int x0 = std::max(0, -off_x);
    const int x1 = std::min(src_w, dst_w - off_x);
    for (int sy = y0; sy < y1; ++sy) {
        const size_t src_row_off = static_cast<size_t>(sy) * static_cast<size_t>(src_w);
        const size_t dst_row_off = static_cast<size_t>(off_y + sy) * static_cast<size_t>(dst_w) + static_cast<size_t>(off_x);
        for (int sx = x0; sx < x1; ++sx) {
            const size_t si = src_row_off + static_cast<size_t>(sx);
            uint32_t sa = src_rgba[si * 4u + 3u];
            if (sa == 0) continue;
            if (mask_rgba) {
                uint32_t ma = mask_rgba[si * 4u + 3u];
                if (ma == 0) continue;
                sa = (sa * ma + 127u) / 255u;
            }
            if (op_u8 < 255u) {
                sa = (sa * op_u8 + 127u) / 255u;
            }
            if (sa == 0) continue;
            uint8_t* dst = dst_rgba + (dst_row_off + static_cast<size_t>(sx)) * 4u;
            uint32_t da = dst[3];
            uint32_t inv_sa = 255u - sa;
            uint32_t oa = sa + (da * inv_sa + 127u) / 255u;
            if (oa == 0) continue;
            for (int c = 0; c < 3; ++c) {
                uint32_t pm = src_rgba[si * 4u + static_cast<size_t>(c)] * sa + (dst[c] * da * inv_sa + 127u) / 255u;
                dst[c] = static_cast<uint8_t>(std::min<uint32_t>(255u, (pm + oa / 2u) / oa));
            }
            dst[3] = static_cast<uint8_t>(std::min<uint32_t>(255u, oa));
        }
    }
}

void raster_polys(uint8_t* rgba, int w, int h,
                  const std::vector<Subpath>& polys,
                  Color color, float opacity, bool evenodd,
                  const ResolvedGradient* grad = nullptr) {
    float eff_op = std::clamp(opacity, 0.0f, 1.0f);
    uint8_t base_a = grad ? clamp_u8(255.0f * eff_op) : clamp_u8(static_cast<float>(color.a) * eff_op);
    if (base_a == 0 || polys.empty()) return;

    std::vector<Edge> edges;
    float min_y = static_cast<float>(h), max_y = 0.0f;
    for (const auto& sp : polys) {
        const auto& poly = sp.pts;
        if (poly.size() < 3) continue;
        for (size_t i = 0; i < poly.size(); ++i) {
            const auto& p0 = poly[i];
            const auto& p1 = poly[(i + 1) % poly.size()];
            float dy = p1.second - p0.second;
            if (std::fabs(dy) < 1e-5f) continue;
            if (p0.second < p1.second) {
                if (p1.second <= 0.0f || p0.second >= static_cast<float>(h)) continue;
                min_y = std::min(min_y, p0.second);
                max_y = std::max(max_y, p1.second);
                edges.push_back({p0.first, p0.second, p1.second, (p1.first - p0.first) / dy, 1});
            } else {
                if (p0.second <= 0.0f || p1.second >= static_cast<float>(h)) continue;
                min_y = std::min(min_y, p1.second);
                max_y = std::max(max_y, p0.second);
                edges.push_back({p1.first, p1.second, p0.second, (p0.first - p1.first) / (-dy), -1});
            }
        }
    }
    if (edges.empty()) return;

    int y0 = std::max(0, static_cast<int>(std::floor(min_y)));
    int y1 = std::min(h, static_cast<int>(std::ceil(max_y)) + 1);
    if (y0 >= y1) return;

    const bool use_active = (edges.size() > 16u && (y1 - y0) > 2);
    if (use_active) {
        std::sort(edges.begin(), edges.end(), [](const Edge& a, const Edge& b) { return a.y0 < b.y0; });
    }
    std::vector<Edge> active;
    if (use_active) active.reserve(std::min<size_t>(edges.size(), 64u));
    size_t next_edge = 0;

    constexpr int kSub = 4;
    std::vector<std::pair<float, int>> xs;
    std::vector<float> cov(static_cast<size_t>(w), 0.0f);

    for (int y = y0; y < y1; ++y) {
        const float row_y0 = static_cast<float>(y);
        const float row_y1 = static_cast<float>(y + 1);
        if (use_active) {
            // Retire edges that end at or before this scanline
            for (size_t i = 0; i < active.size(); ) {
                if (active[i].y1 <= row_y0) {
                    active[i] = active.back();
                    active.pop_back();
                } else {
                    ++i;
                }
            }
            // Activate edges starting before the bottom of this scanline
            while (next_edge < edges.size() && edges[next_edge].y0 < row_y1) {
                if (edges[next_edge].y1 > row_y0) active.push_back(edges[next_edge]);
                ++next_edge;
            }
            if (active.size() < 2u) continue;
        }
        const auto& row_edges = use_active ? active : edges;

        std::fill(cov.begin(), cov.end(), 0.0f);
        for (int s = 0; s < kSub; ++s) {
            float sy = row_y0 + (static_cast<float>(s) + 0.5f) / kSub;
            xs.clear();
            for (const auto& e : row_edges) {
                if (sy >= e.y0 && sy < e.y1) {
                    xs.emplace_back(e.x0 + (sy - e.y0) * e.dx_dy, e.dir);
                }
            }
            if (xs.size() < 2) continue;
            std::sort(xs.begin(), xs.end(), [](const auto& a, const auto& b) { return a.first < b.first; });

            int winding = 0;
            for (size_t i = 0; i + 1 < xs.size(); ++i) {
                winding += xs[i].second;
                bool inside = evenodd ? ((winding & 1) != 0) : (winding != 0);
                if (!inside) continue;
                float a = std::clamp(xs[i].first, 0.0f, static_cast<float>(w));
                float b = std::clamp(xs[i + 1].first, 0.0f, static_cast<float>(w));
                if (b <= a) continue;
                int ix0 = static_cast<int>(std::floor(a));
                int ix1 = static_cast<int>(std::floor(b));
                if (ix0 == ix1) {
                    if (ix0 >= 0 && ix0 < w) cov[static_cast<size_t>(ix0)] += (b - a);
                } else {
                    if (ix0 >= 0 && ix0 < w) cov[static_cast<size_t>(ix0)] += (static_cast<float>(ix0 + 1) - a);
                    for (int x = std::max(0, ix0 + 1); x < std::min(w, ix1); ++x) cov[static_cast<size_t>(x)] += 1.0f;
                    if (ix1 >= 0 && ix1 < w) cov[static_cast<size_t>(ix1)] += (b - static_cast<float>(ix1));
                }
            }
        }
        uint8_t* row = rgba + static_cast<size_t>(y) * w * 4u;
        if (!grad) {
            for (int x = 0; x < w; ++x) {
                if (cov[static_cast<size_t>(x)] > 0.0f) {
                    float c = std::clamp(cov[static_cast<size_t>(x)] / kSub, 0.0f, 1.0f);
                    blend_px(row + static_cast<size_t>(x) * 4u, color, clamp_u8(static_cast<float>(base_a) * c));
                }
            }
        } else {
            const float py = static_cast<float>(y) + 0.5f;
            for (int x = 0; x < w; ++x) {
                if (cov[static_cast<size_t>(x)] > 0.0f) {
                    float c = std::clamp(cov[static_cast<size_t>(x)] / kSub, 0.0f, 1.0f);
                    Color gc = grad->sample(static_cast<float>(x) + 0.5f, py);
                    uint8_t sa = clamp_u8(static_cast<float>(gc.a) * eff_op * c);
                    if (sa) blend_px(row + static_cast<size_t>(x) * 4u, gc, sa);
                }
            }
        }
    }
}

void push_disk(std::vector<Subpath>& out, float cx, float cy, float r) {
    constexpr int kSegs = 10;
    Subpath sp;
    sp.closed = true;
    sp.pts.reserve(kSegs);
    for (int k = 0; k < kSegs; ++k) {
        float a = 2.0f * kSvgPi * static_cast<float>(k) / kSegs;
        sp.pts.emplace_back(cx + std::cos(a) * r, cy + std::sin(a) * r);
    }
    out.push_back(std::move(sp));
}

std::vector<Subpath> dash_polylines(const std::vector<Subpath>& polys,
                                    const std::vector<float>& dasharray,
                                    float dashoffset) {
    if (dasharray.empty()) return polys;
    float pat_len = 0.0f;
    for (float v : dasharray) pat_len += v;
    if (pat_len <= 1e-4f) return polys;

    float off = std::fmod(dashoffset, pat_len);
    if (off < 0.0f) off += pat_len;

    std::vector<Subpath> out;
    for (const auto& sp : polys) {
        if (sp.pts.size() < 2) continue;
        size_t idx = 0;
        float rem = off;
        while (rem >= dasharray[idx] && dasharray[idx] >= 0.0f) {
            rem -= dasharray[idx];
            idx = (idx + 1) % dasharray.size();
        }
        float left = dasharray[idx] - rem;
        bool on = ((idx & 1u) == 0u);

        Subpath cur;
        cur.closed = false;
        const size_t nsegs = sp.closed ? sp.pts.size() : (sp.pts.size() - 1);
        for (size_t i = 0; i < nsegs; ++i) {
            auto p0 = sp.pts[i];
            auto p1 = sp.pts[(i + 1) % sp.pts.size()];
            float dx = p1.first - p0.first;
            float dy = p1.second - p0.second;
            float seg_len = std::hypot(dx, dy);
            if (seg_len < 1e-5f) continue;

            float pos = 0.0f;
            while (pos < seg_len - 1e-5f) {
                if (left <= 1e-5f) {
                    if (on && cur.pts.size() >= 2) out.push_back(std::move(cur));
                    cur.pts.clear();
                    idx = (idx + 1) % dasharray.size();
                    on = ((idx & 1u) == 0u);
                    left = dasharray[idx];
                    if (left <= 1e-5f) continue;
                }
                float take = std::min(left, seg_len - pos);
                float t0 = pos / seg_len;
                float t1 = (pos + take) / seg_len;
                std::pair<float, float> a{p0.first + dx * t0, p0.second + dy * t0};
                std::pair<float, float> b{p0.first + dx * t1, p0.second + dy * t1};
                if (on) {
                    if (cur.pts.empty()) cur.pts.push_back(a);
                    cur.pts.push_back(b);
                }
                pos += take;
                left -= take;
                if (left <= 1e-5f) {
                    if (on && cur.pts.size() >= 2) out.push_back(std::move(cur));
                    cur.pts.clear();
                    idx = (idx + 1) % dasharray.size();
                    on = ((idx & 1u) == 0u);
                    left = dasharray[idx];
                }
            }
        }
        if (on && cur.pts.size() >= 2) out.push_back(std::move(cur));
    }
    return out;
}

void stroke_polylines(uint8_t* rgba, int w, int h,
                      const std::vector<Subpath>& polys,
                      Color color, float stroke_w, float opacity,
                      LineCap line_cap, bool round_join,
                      const ResolvedGradient* grad = nullptr) {
    if (stroke_w <= 0.0f || (!grad && color.transparent()) || opacity <= 0.0f) return;
    float hw = std::max(0.5f, stroke_w * 0.5f);
    std::vector<Subpath> shapes;
    for (const auto& sp : polys) {
        const auto& poly = sp.pts;
        if (poly.size() < 2) continue;
        size_t n = sp.closed ? poly.size() : (poly.size() - 1);
        for (size_t i = 0; i < n; ++i) {
            auto p0 = poly[i], p1 = poly[(i + 1) % poly.size()];
            float dx = p1.first - p0.first, dy = p1.second - p0.second;
            float len = std::sqrt(dx * dx + dy * dy);
            if (len < 1e-4f) continue;
            float ux = dx / len, uy = dy / len;
            float nx = -uy * hw, ny = ux * hw;
            if (line_cap == LineCap::Square && !sp.closed) {
                if (i == 0) { p0.first -= ux * hw; p0.second -= uy * hw; }
                if (i + 1 == n) { p1.first += ux * hw; p1.second += uy * hw; }
            }
            Subpath q;
            q.closed = true;
            q.pts = {{p0.first + nx, p0.second + ny}, {p0.first - nx, p0.second - ny},
                     {p1.first - nx, p1.second - ny}, {p1.first + nx, p1.second + ny}};
            shapes.push_back(std::move(q));
        }
        if (line_cap == LineCap::Round && !sp.closed) {
            push_disk(shapes, poly.front().first, poly.front().second, hw);
            push_disk(shapes, poly.back().first, poly.back().second, hw);
        }
        if (round_join || hw >= 0.75f) {
            size_t start = sp.closed ? 0 : 1;
            size_t end = sp.closed ? poly.size() : (poly.size() - 1);
            for (size_t i = start; i < end; ++i)
                push_disk(shapes, poly[i].first, poly[i].second, hw);
        }
    }
    raster_polys(rgba, w, h, shapes, color, opacity, false, grad);
}

void flatten_cubic(float x0, float y0, float x1, float y1, float x2, float y2, float x3, float y3,
                   float tol_sq, std::vector<std::pair<float, float>>& out, int depth = 0) {
    float dx = x3 - x0, dy = y3 - y0;
    float d2 = std::fabs((x1 - x3) * dy - (y1 - y3) * dx);
    float d3 = std::fabs((x2 - x3) * dy - (y2 - y3) * dx);
    if (depth >= 8 || (d2 + d3) * (d2 + d3) <= tol_sq * (dx * dx + dy * dy + 1e-6f)) {
        out.emplace_back(x3, y3);
        return;
    }
    float x01 = (x0 + x1) * 0.5f, y01 = (y0 + y1) * 0.5f;
    float x12 = (x1 + x2) * 0.5f, y12 = (y1 + y2) * 0.5f;
    float x23 = (x2 + x3) * 0.5f, y23 = (y2 + y3) * 0.5f;
    float x012 = (x01 + x12) * 0.5f, y012 = (y01 + y12) * 0.5f;
    float x123 = (x12 + x23) * 0.5f, y123 = (y12 + y23) * 0.5f;
    float xm = (x012 + x123) * 0.5f, ym = (y012 + y123) * 0.5f;
    flatten_cubic(x0, y0, x01, y01, x012, y012, xm, ym, tol_sq, out, depth + 1);
    flatten_cubic(xm, ym, x123, y123, x23, y23, x3, y3, tol_sq, out, depth + 1);
}

void flatten_quad(float x0, float y0, float x1, float y1, float x2, float y2,
                  float tol_sq, std::vector<std::pair<float, float>>& out, int depth = 0) {
    float mx = (x0 + x2) * 0.5f, my = (y0 + y2) * 0.5f;
    float dx = x1 - mx, dy = y1 - my;
    if (depth >= 8 || dx * dx + dy * dy <= tol_sq) {
        out.emplace_back(x2, y2);
        return;
    }
    float x01 = (x0 + x1) * 0.5f, y01 = (y0 + y1) * 0.5f;
    float x12 = (x1 + x2) * 0.5f, y12 = (y1 + y2) * 0.5f;
    float xm = (x01 + x12) * 0.5f, ym = (y01 + y12) * 0.5f;
    flatten_quad(x0, y0, x01, y01, xm, ym, tol_sq, out, depth + 1);
    flatten_quad(xm, ym, x12, y12, x2, y2, tol_sq, out, depth + 1);
}

void flatten_arc(float x1, float y1, float rx, float ry, float rot_deg, bool large_arc, bool sweep,
                 float x2, float y2, float scale, std::vector<std::pair<float, float>>& out) {
    rx = std::fabs(rx); ry = std::fabs(ry);
    if (rx < 1e-4f || ry < 1e-4f || (std::fabs(x1 - x2) < 1e-4f && std::fabs(y1 - y2) < 1e-4f)) {
        out.emplace_back(x2, y2);
        return;
    }
    float phi = rot_deg * kSvgPi / 180.0f;
    float cp = std::cos(phi), sp = std::sin(phi);
    float dx2 = (x1 - x2) * 0.5f, dy2 = (y1 - y2) * 0.5f;
    float x1p = cp * dx2 + sp * dy2;
    float y1p = -sp * dx2 + cp * dy2;
    float lam = (x1p * x1p) / (rx * rx) + (y1p * y1p) / (ry * ry);
    if (lam > 1.0f) { float sl = std::sqrt(lam); rx *= sl; ry *= sl; }

    float num = std::max(0.0f, rx * rx * ry * ry - rx * rx * y1p * y1p - ry * ry * x1p * x1p);
    float den = rx * rx * y1p * y1p + ry * ry * x1p * x1p;
    float coef = std::sqrt(den > 1e-9f ? (num / den) : 0.0f);
    if (large_arc == sweep) coef = -coef;
    float cxp = coef * (rx * y1p / ry);
    float cyp = coef * (-ry * x1p / rx);
    float cx = cp * cxp - sp * cyp + (x1 + x2) * 0.5f;
    float cy = sp * cxp + cp * cyp + (y1 + y2) * 0.5f;

    auto ang = [](float ux, float uy, float vx, float vy) {
        float dot = ux * vx + uy * vy;
        float len = std::sqrt((ux * ux + uy * uy) * (vx * vx + vy * vy));
        float a = std::acos(std::clamp(len > 1e-9f ? dot / len : 1.0f, -1.0f, 1.0f));
        return (ux * vy - uy * vx < 0.0f) ? -a : a;
    };
    float ux = (x1p - cxp) / rx, uy = (y1p - cyp) / ry;
    float vx = (-x1p - cxp) / rx, vy = (-y1p - cyp) / ry;
    float theta1 = ang(1.0f, 0.0f, ux, uy);
    float dtheta = ang(ux, uy, vx, vy);
    if (!sweep && dtheta > 0.0f) dtheta -= 2.0f * kSvgPi;
    else if (sweep && dtheta < 0.0f) dtheta += 2.0f * kSvgPi;

    float r_px = std::max(rx, ry) * std::max(scale, 0.25f);
    float max_step = (r_px > 1.0f)
        ? (2.0f * std::acos(std::clamp(1.0f - 0.25f / r_px, -1.0f, 1.0f)))
        : (kSvgPi / 8.0f);
    max_step = std::clamp(max_step, kSvgPi / 64.0f, kSvgPi / 8.0f);
    int segs = std::clamp(static_cast<int>(std::ceil(std::fabs(dtheta) / max_step)), 4, 128);
    for (int i = 1; i <= segs; ++i) {
        float t = theta1 + dtheta * (static_cast<float>(i) / segs);
        float px = rx * std::cos(t), py = ry * std::sin(t);
        out.emplace_back(cp * px - sp * py + cx, sp * px + cp * py + cy);
    }
}

void parse_path_d(std::string_view d, float scale, std::vector<Subpath>& polys) {
    float tol = 0.25f / std::max(scale, 1e-3f);
    float tol_sq = tol * tol;

    size_t i = 0, n = d.size();
    auto skip = [&]() {
        while (i < n && (is_ascii_space(d[i]) || d[i] == ',')) ++i;
    };
    auto read_num = [&](float& out) -> bool {
        skip();
        if (i >= n) return false;
        size_t start = i;
        if (d[i] == '+' || d[i] == '-') ++i;
        bool dot = false, any = false;
        while (i < n && (is_ascii_digit(d[i]) || (!dot && d[i] == '.'))) {
            if (d[i] == '.') dot = true;
            else any = true;
            ++i;
        }
        if (!any) { i = start; return false; }
        if (i < n && (d[i] == 'e' || d[i] == 'E')) {
            size_t epos = i++;
            if (i < n && (d[i] == '+' || d[i] == '-')) ++i;
            bool edig = false;
            while (i < n && is_ascii_digit(d[i])) { edig = true; ++i; }
            if (!edig) i = epos;
        }
        const size_t nlen = i - start;
        char num_buf[64];
        if (nlen < sizeof(num_buf)) {
            std::memcpy(num_buf, d.data() + start, nlen);
            num_buf[nlen] = '\0';
            out = std::strtof(num_buf, nullptr);
        } else {
            std::string tmp(d.substr(start, nlen));
            out = std::strtof(tmp.c_str(), nullptr);
        }
        return true;
    };
    auto read_flag = [&](bool& out) -> bool {
        skip();
        if (i >= n || (d[i] != '0' && d[i] != '1')) return false;
        out = (d[i++] == '1');
        return true;
    };

    float cx = 0, cy = 0, sx = 0, sy = 0, px2 = 0, py2 = 0;
    char cmd = 0, prev_cmd = 0;
    Subpath cur;
    auto flush = [&](bool is_closed) {
        if (cur.pts.size() >= 2) {
            cur.closed = is_closed;
            polys.push_back(std::move(cur));
        }
        cur.pts.clear();
        cur.closed = false;
    };

    while (i < n) {
        skip();
        if (i >= n) break;
        if (is_ascii_alpha(d[i])) {
            cmd = d[i++];
        } else if (cmd == 0) {
            break;
        }
        const bool rel = (cmd >= 'a' && cmd <= 'z');
        const char up = rel ? static_cast<char>(cmd - ('a' - 'A')) : cmd;

        if (up == 'Z') {
            if (!cur.pts.empty()) flush(true);
            cx = sx; cy = sy;
            prev_cmd = up; cmd = 0;
            continue;
        }
        if (up == 'M') {
            float x = 0, y = 0;
            if (!read_num(x) || !read_num(y)) break;
            flush(false);
            cx = rel ? (cx + x) : x;
            cy = rel ? (cy + y) : y;
            sx = cx; sy = cy;
            cur.pts.emplace_back(cx, cy);
            cmd = rel ? 'l' : 'L';
            prev_cmd = 'M';
        } else if (up == 'L') {
            float x = 0, y = 0;
            if (!read_num(x) || !read_num(y)) break;
            if (cur.pts.empty()) cur.pts.emplace_back(cx, cy);
            cx = rel ? (cx + x) : x;
            cy = rel ? (cy + y) : y;
            cur.pts.emplace_back(cx, cy);
            prev_cmd = 'L';
        } else if (up == 'H') {
            float x = 0;
            if (!read_num(x)) break;
            if (cur.pts.empty()) cur.pts.emplace_back(cx, cy);
            cx = rel ? (cx + x) : x;
            cur.pts.emplace_back(cx, cy);
            prev_cmd = 'H';
        } else if (up == 'V') {
            float y = 0;
            if (!read_num(y)) break;
            if (cur.pts.empty()) cur.pts.emplace_back(cx, cy);
            cy = rel ? (cy + y) : y;
            cur.pts.emplace_back(cx, cy);
            prev_cmd = 'V';
        } else if (up == 'C') {
            float x1 = 0, y1 = 0, x2 = 0, y2 = 0, x = 0, y = 0;
            if (!read_num(x1) || !read_num(y1) || !read_num(x2) || !read_num(y2) || !read_num(x) || !read_num(y)) break;
            if (cur.pts.empty()) cur.pts.emplace_back(cx, cy);
            if (rel) { x1 += cx; y1 += cy; x2 += cx; y2 += cy; x += cx; y += cy; }
            flatten_cubic(cx, cy, x1, y1, x2, y2, x, y, tol_sq, cur.pts);
            px2 = x2; py2 = y2; cx = x; cy = y;
            prev_cmd = 'C';
        } else if (up == 'S') {
            float x2 = 0, y2 = 0, x = 0, y = 0;
            if (!read_num(x2) || !read_num(y2) || !read_num(x) || !read_num(y)) break;
            if (cur.pts.empty()) cur.pts.emplace_back(cx, cy);
            float x1 = (prev_cmd == 'C' || prev_cmd == 'S') ? (2 * cx - px2) : cx;
            float y1 = (prev_cmd == 'C' || prev_cmd == 'S') ? (2 * cy - py2) : cy;
            if (rel) { x2 += cx; y2 += cy; x += cx; y += cy; }
            flatten_cubic(cx, cy, x1, y1, x2, y2, x, y, tol_sq, cur.pts);
            px2 = x2; py2 = y2; cx = x; cy = y;
            prev_cmd = 'S';
        } else if (up == 'Q') {
            float x1 = 0, y1 = 0, x = 0, y = 0;
            if (!read_num(x1) || !read_num(y1) || !read_num(x) || !read_num(y)) break;
            if (cur.pts.empty()) cur.pts.emplace_back(cx, cy);
            if (rel) { x1 += cx; y1 += cy; x += cx; y += cy; }
            flatten_quad(cx, cy, x1, y1, x, y, tol_sq, cur.pts);
            px2 = x1; py2 = y1; cx = x; cy = y;
            prev_cmd = 'Q';
        } else if (up == 'T') {
            float x = 0, y = 0;
            if (!read_num(x) || !read_num(y)) break;
            if (cur.pts.empty()) cur.pts.emplace_back(cx, cy);
            float x1 = (prev_cmd == 'Q' || prev_cmd == 'T') ? (2 * cx - px2) : cx;
            float y1 = (prev_cmd == 'Q' || prev_cmd == 'T') ? (2 * cy - py2) : cy;
            if (rel) { x += cx; y += cy; }
            flatten_quad(cx, cy, x1, y1, x, y, tol_sq, cur.pts);
            px2 = x1; py2 = y1; cx = x; cy = y;
            prev_cmd = 'T';
        } else if (up == 'A') {
            float rx = 0, ry = 0, rot = 0, x = 0, y = 0;
            bool la = false, sw = false;
            if (!read_num(rx) || !read_num(ry) || !read_num(rot) || !read_flag(la) || !read_flag(sw) || !read_num(x) || !read_num(y)) break;
            if (cur.pts.empty()) cur.pts.emplace_back(cx, cy);
            if (rel) { x += cx; y += cy; }
            flatten_arc(cx, cy, rx, ry, rot, la, sw, x, y, scale, cur.pts);
            cx = x; cy = y;
            prev_cmd = 'A';
        } else {
            break;
        }
    }
    flush(false);
}

Mat2D parse_transform(std::string_view s) {
    Mat2D m;
    size_t i = 0, n = s.size();
    while (i < n) {
        while (i < n && (is_ascii_space(s[i]) || s[i] == ',')) ++i;
        size_t ns = i;
        while (i < n && is_ascii_alpha(s[i])) ++i;
        std::string_view fn = s.substr(ns, i - ns);
        while (i < n && is_ascii_space(s[i])) ++i;
        if (i >= n || s[i] != '(') break;
        ++i;
        size_t close = s.find(')', i);
        if (close == std::string_view::npos) break;
        std::string_view body = s.substr(i, close - i);
        i = close + 1;

        float v[6]{};
        int cnt = 0;
        size_t p = 0;
        while (p < body.size() && cnt < 6) {
            while (p < body.size() && (is_ascii_space(body[p]) || body[p] == ',')) ++p;
            size_t st = p;
            while (p < body.size() && !is_ascii_space(body[p]) && body[p] != ',') ++p;
            if (p > st && parse_float(body.substr(st, p - st), v[cnt])) ++cnt;
        }
        Mat2D t;
        if (ascii_ieq(fn, "translate") && cnt >= 1) {
            t.e = v[0]; t.f = (cnt >= 2) ? v[1] : 0.0f;
        } else if (ascii_ieq(fn, "scale") && cnt >= 1) {
            t.a = v[0]; t.d = (cnt >= 2) ? v[1] : v[0];
        } else if (ascii_ieq(fn, "rotate") && cnt >= 1) {
            float rad = v[0] * kSvgPi / 180.0f;
            float co = std::cos(rad), si = std::sin(rad);
            if (cnt >= 3) {
                Mat2D t1{1, 0, 0, 1, v[1], v[2]}, r{co, si, -si, co, 0, 0}, t2{1, 0, 0, 1, -v[1], -v[2]};
                t = t1.mul(r).mul(t2);
            } else {
                t = {co, si, -si, co, 0, 0};
            }
        } else if (ascii_ieq(fn, "skewX") && cnt >= 1) {
            t.c = std::tan(v[0] * kSvgPi / 180.0f);
        } else if (ascii_ieq(fn, "skewY") && cnt >= 1) {
            t.b = std::tan(v[0] * kSvgPi / 180.0f);
        } else if (ascii_ieq(fn, "matrix") && cnt == 6) {
            t = {v[0], v[1], v[2], v[3], v[4], v[5]};
        }
        m = m.mul(t);
    }
    return m;
}

bool parse_viewbox(std::string_view vb, float& x, float& y, float& w, float& h) {
    float vals[4]{};
    int cnt = 0;
    size_t p = 0;
    while (p < vb.size() && cnt < 4) {
        while (p < vb.size() && (is_ascii_space(vb[p]) || vb[p] == ',')) ++p;
        size_t s = p;
        while (p < vb.size() && !is_ascii_space(vb[p]) && vb[p] != ',') ++p;
        if (p > s && parse_float(vb.substr(s, p - s), vals[cnt])) ++cnt;
    }
    if (cnt == 4 && vals[2] > 0.0f && vals[3] > 0.0f) {
        x = vals[0]; y = vals[1]; w = vals[2]; h = vals[3];
        return true;
    }
    return false;
}

bool parse_svg_px_length(std::string_view raw, float& out) {
    raw = trim_view(raw);
    if (raw.empty() || raw.back() == '%') return false;
    float v = 0.0f;
    if (!parse_float(raw, v) || v <= 0.0f) return false;

    size_t u = 0;
    while (u < raw.size() && (is_ascii_digit(raw[u]) || raw[u] == '.' || raw[u] == '-' || raw[u] == '+' ||
                              raw[u] == 'e' || raw[u] == 'E')) {
        ++u;
    }
    std::string_view unit = trim_view(raw.substr(u));
    if (unit.empty() || ascii_ieq(unit, "px")) { out = v; return true; }
    if (ascii_ieq(unit, "in")) { out = v * 96.0f; return true; }
    if (ascii_ieq(unit, "cm")) { out = v * (96.0f / 2.54f); return true; }
    if (ascii_ieq(unit, "mm")) { out = v * (96.0f / 25.4f); return true; }
    if (ascii_ieq(unit, "pt")) { out = v * (96.0f / 72.0f); return true; }
    if (ascii_ieq(unit, "pc")) { out = v * 16.0f; return true; }
    if (ascii_ieq(unit, "q"))  { out = v * (96.0f / 101.6f); return true; }
    // Relative units (em/rem/vw/vh/ex/ch) cannot resolve without layout font/viewport context here
    return false;
}

std::string_view extract_ref_id(std::string_view raw) {
    raw = trim_view(raw);
    if (raw.size() >= 2 && ((raw.front() == '"' && raw.back() == '"') ||
                            (raw.front() == '\'' && raw.back() == '\''))) {
        raw = trim_view(raw.substr(1, raw.size() - 2));
    }
    if (!raw.empty() && raw.front() == '#') return raw.substr(1);
    return {};
}

std::string_view extract_url_or_ref_id(std::string_view raw) {
    raw = trim_view(raw);
    if (ascii_istarts_with(raw, "url(")) {
        size_t close = raw.find(')');
        if (close != std::string_view::npos) {
            return extract_ref_id(raw.substr(4, close - 4));
        }
        return {};
    }
    return extract_ref_id(raw);
}

bool parse_grad_coord(std::string_view raw, bool user_space, float vb_ref, float& out) {
    raw = trim_view(raw);
    if (raw.empty()) return false;
    bool pct = (raw.back() == '%');
    if (pct) raw = trim_view(raw.substr(0, raw.size() - 1));
    float v = 0.0f;
    if (!parse_float(raw, v)) return false;
    if (pct) {
        out = user_space ? (v * 0.01f * vb_ref) : (v * 0.01f);
    } else {
        out = v;
    }
    return true;
}

void collect_gradient_stops(const Node* grad, Color current_color, SvgContext& ctx,
                            std::vector<GradientStop>& out) {
    float prev_off = 0.0f;
    for (const auto& ch : grad->children) {
        if (!ch->is_element() || ch->tag != "stop") continue;
        float off = prev_off;
        if (ch->has_attr("offset")) {
            std::string_view ov = trim_view(ch->attr("offset"));
            if (!ov.empty()) {
                bool pct = (ov.back() == '%');
                float v = 0.0f;
                if (parse_float(pct ? ov.substr(0, ov.size() - 1) : ov, v)) {
                    off = std::clamp(pct ? (v * 0.01f) : v, 0.0f, 1.0f);
                }
            }
        }
        off = std::max(prev_off, off);
        prev_off = off;

        Color sc = Color::black();
        float so = 1.0f;
        auto check_kv = [&](std::string_view k, std::string_view v) {
            v = trim_view(v);
            if (ascii_ieq(k, "stop-color")) {
                if (ascii_ieq(v, "currentColor")) sc = current_color;
                else parse_css_color(v, sc);
            } else if (ascii_ieq(k, "stop-opacity")) {
                float o = 1.0f;
                if (parse_float(v, o)) so = std::clamp(o, 0.0f, 1.0f);
            }
        };
        for (const auto& kv : ch->attrs) {
            if (!ascii_ieq(kv.first, "style")) check_kv(kv.first, kv.second);
        }
        for (const auto& sheet : ctx.sheets) {
            for (const auto& rule : sheet.rules) {
                bool matched = false;
                for (const auto& sel : rule.selectors) {
                    if (matches_selector(ch.get(), sel)) { matched = true; break; }
                }
                if (!matched) continue;
                for (const auto& d : rule.declarations) check_kv(d.property, d.value);
            }
        }
        if (ch->has_attr("style")) {
            for (const auto& d : parse_inline_style(ch->attr("style"))) check_kv(d.property, d.value);
        }
        sc.a = clamp_u8(static_cast<float>(sc.a) * so);
        out.push_back({off, sc});
    }
}

bool resolve_gradient(const Node* grad_node, const Mat2D& elem_xf,
                      float bx0, float by0, float bx1, float by1,
                      Color current_color, SvgContext& ctx, ResolvedGradient& out) {
    if (!grad_node) return false;
    std::vector<const Node*> chain;
    chain.reserve(8);
    const Node* cur = grad_node;
    while (cur && chain.size() < 8) {
        bool seen = false;
        for (const Node* p : chain) {
            if (p == cur) { seen = true; break; }
        }
        if (seen) break;
        chain.push_back(cur);
        std::string_view href = cur->has_attr("href") ? cur->attr("href") : cur->attr("xlink:href");
        std::string_view rid = extract_ref_id(href);
        if (rid.empty()) break;
        const Node* next = ctx.find_by_id(rid);
        if (!next || (next->tag != "lineargradient" && next->tag != "radialgradient")) break;
        cur = next;
    }

    auto find_attr = [&](std::string_view name, std::string_view& val) -> bool {
        for (const Node* g : chain) {
            if (g->has_attr(name)) {
                val = g->attr(name);
                return true;
            }
        }
        return false;
    };

    out = ResolvedGradient{};
    out.type = (grad_node->tag == "radialgradient") ? ResolvedGradient::Type::Radial
                                                    : ResolvedGradient::Type::Linear;

    for (const Node* g : chain) {
        collect_gradient_stops(g, current_color, ctx, out.stops);
        if (!out.stops.empty()) break;
    }
    if (out.stops.empty()) return false;

    bool user_space = false;
    std::string_view v;
    if (find_attr("gradientunits", v) && ascii_ieq(trim_view(v), "userSpaceOnUse")) {
        user_space = true;
    }
    if (find_attr("spreadmethod", v)) {
        v = trim_view(v);
        if (ascii_ieq(v, "reflect")) out.spread = ResolvedGradient::Spread::Reflect;
        else if (ascii_ieq(v, "repeat")) out.spread = ResolvedGradient::Spread::Repeat;
        else out.spread = ResolvedGradient::Spread::Pad;
    }
    Mat2D grad_xf;
    if (find_attr("gradienttransform", v)) {
        grad_xf = parse_transform(v);
    }

    Mat2D g2p;
    if (user_space) {
        g2p = elem_xf.mul(grad_xf);
    } else {
        float bw = bx1 - bx0;
        float bh = by1 - by0;
        if (bw < 1e-5f) bw = 1.0f;
        if (bh < 1e-5f) bh = 1.0f;
        Mat2D bbox_xf{bw, 0.0f, 0.0f, bh, bx0, by0};
        g2p = elem_xf.mul(bbox_xf).mul(grad_xf);
    }
    if (!g2p.invert(out.px_to_grad)) return false;

    if (out.type == ResolvedGradient::Type::Linear) {
        float x1 = 0.0f, y1 = 0.0f;
        float x2 = user_space ? ctx.vb_w : 1.0f;
        float y2 = 0.0f;
        if (find_attr("x1", v)) parse_grad_coord(v, user_space, ctx.vb_w, x1);
        if (find_attr("y1", v)) parse_grad_coord(v, user_space, ctx.vb_h, y1);
        if (find_attr("x2", v)) parse_grad_coord(v, user_space, ctx.vb_w, x2);
        if (find_attr("y2", v)) parse_grad_coord(v, user_space, ctx.vb_h, y2);
        out.x1 = x1;
        out.y1 = y1;
        out.dx = x2 - x1;
        out.dy = y2 - y1;
        float len2 = out.dx * out.dx + out.dy * out.dy;
        if (len2 < 1e-12f) {
            out.linear_degenerate = true;
        } else {
            out.inv_len2 = 1.0f / len2;
        }
    } else {
        float vb_diag = std::hypot(ctx.vb_w, ctx.vb_h) * 0.70710678f;
        float cx = user_space ? (ctx.vb_w * 0.5f) : 0.5f;
        float cy = user_space ? (ctx.vb_h * 0.5f) : 0.5f;
        float r  = user_space ? (vb_diag * 0.5f) : 0.5f;
        if (find_attr("cx", v)) parse_grad_coord(v, user_space, ctx.vb_w, cx);
        if (find_attr("cy", v)) parse_grad_coord(v, user_space, ctx.vb_h, cy);
        if (find_attr("r", v)) parse_grad_coord(v, user_space, vb_diag, r);
        float fx = cx, fy = cy;
        if (find_attr("fx", v)) parse_grad_coord(v, user_space, ctx.vb_w, fx);
        if (find_attr("fy", v)) parse_grad_coord(v, user_space, ctx.vb_h, fy);
        out.cx = cx; out.cy = cy; out.r = r;
        if (r <= 1e-6f) {
            out.radial_degenerate = true;
        } else {
            float dfx = fx - cx, dfy = fy - cy;
            float dist = std::hypot(dfx, dfy);
            if (dist >= r * 0.999f && dist > 1e-9f) {
                float s = (r * 0.999f) / dist;
                fx = cx + dfx * s;
                fy = cy + dfy * s;
            }
            out.fx = fx;
            out.fy = fy;
            out.ex = cx - fx;
            out.ey = cy - fy;
            out.radial_A = std::max(1e-9f, r * r - (out.ex * out.ex + out.ey * out.ey));
        }
    }
    return true;
}

bool resolve_gradient_color(const Node* grad, Color current_color, SvgContext& ctx, Color& out, int depth = 0) {
    if (!grad || depth > 8) return false;
    std::vector<GradientStop> stops;
    collect_gradient_stops(grad, current_color, ctx, stops);
    if (!stops.empty()) {
        out = stops[stops.size() / 2].color;
        return true;
    }
    std::string_view href = grad->has_attr("href") ? grad->attr("href") : grad->attr("xlink:href");
    std::string_view rid = extract_ref_id(href);
    if (!rid.empty()) return resolve_gradient_color(ctx.find_by_id(rid), current_color, ctx, out, depth + 1);
    return false;
}

bool parse_svg_paint(std::string_view val, Color current_color, SvgContext& ctx,
                     Color& out, const Node*& grad_out, bool& enabled, bool& is_current) {
    val = trim_view(val);
    if (val.empty() || ascii_ieq(val, "inherit")) return false;
    if (ascii_ieq(val, "none")) {
        grad_out = nullptr;
        enabled = false;
        is_current = false;
        return true;
    }
    if (ascii_ieq(val, "currentColor")) {
        out = current_color;
        grad_out = nullptr;
        enabled = true;
        is_current = true;
        return true;
    }
    if (ascii_istarts_with(val, "url(")) {
        size_t close = val.find(')');
        if (close != std::string_view::npos) {
            std::string_view inside = val.substr(4, close - 4);
            std::string_view rid = extract_ref_id(inside);
            if (!rid.empty()) {
                if (const Node* ref = ctx.find_by_id(rid)) {
                    if (ref->tag == "lineargradient" || ref->tag == "radialgradient") {
                        Color gc = current_color;
                        resolve_gradient_color(ref, current_color, ctx, gc);
                        out = gc;
                        grad_out = ref;
                        enabled = true;
                        is_current = false;
                        return true;
                    }
                }
            }
            std::string_view rest = trim_view(val.substr(close + 1));
            Color c;
            if (!rest.empty() && parse_css_color(rest, c)) {
                out = c;
                grad_out = nullptr;
                enabled = true;
                is_current = false;
                return true;
            }
        }
        out = current_color;
        grad_out = nullptr;
        enabled = true;
        is_current = true;
        return true;
    }
    Color c;
    if (parse_css_color(val, c)) {
        out = c;
        grad_out = nullptr;
        enabled = true;
        is_current = false;
        return true;
    }
    return false;
}

void parse_dasharray(std::string_view v, std::vector<float>& out) {
    v = trim_view(v);
    if (v.empty() || ascii_ieq(v, "inherit")) return;
    if (ascii_ieq(v, "none")) {
        out.clear();
        return;
    }
    std::vector<float> vals;
    size_t p = 0, n = v.size();
    while (p < n) {
        while (p < n && (is_ascii_space(v[p]) || v[p] == ',')) ++p;
        size_t s = p;
        while (p < n && !is_ascii_space(v[p]) && v[p] != ',') ++p;
        if (p > s) {
            float f = 0.0f;
            if (!parse_float(v.substr(s, p - s), f) || f < 0.0f) return;
            vals.push_back(f);
        }
    }
    if (vals.empty()) return;
    if (vals.size() & 1u) {
        size_t orig = vals.size();
        vals.reserve(orig * 2u);
        for (size_t i = 0; i < orig; ++i) vals.push_back(vals[i]);
    }
    out = std::move(vals);
}

void apply_svg_style(const Node* node, SvgStyle& st, SvgContext& ctx,
                     bool& display_none, float& elem_opacity, std::string_view& clip_path_id) {
    display_none = false;
    elem_opacity = 1.0f;
    clip_path_id = {};

    // Collect declarations in CSS cascade priority order:
    // 0: presentation attributes, 1: <style> normal, 2: inline normal,
    // 3: <style> !important, 4: inline !important.
    struct Entry {
        int tier;
        uint32_t spec;
        uint32_t order;
        std::string_view prop;
        std::string_view val;
    };
    std::vector<Entry> entries;

    uint32_t seq = 0;
    for (const auto& kv : node->attrs) {
        if (ascii_ieq(kv.first, "style")) continue;
        entries.push_back({0, 0, seq++, kv.first, kv.second});
    }

    for (const auto& sheet : ctx.sheets) {
        for (const auto& rule : sheet.rules) {
            uint32_t best_spec = 0;
            bool matched = false;
            for (const auto& sel : rule.selectors) {
                if (matches_selector(node, sel)) {
                    uint32_t sp = sel.specificity.packed();
                    if (!matched || sp > best_spec) best_spec = sp;
                    matched = true;
                }
            }
            if (!matched) continue;
            for (const auto& d : rule.declarations) {
                entries.push_back({d.important ? 3 : 1, best_spec, rule.order, d.property, d.value});
            }
        }
    }

    std::vector<Declaration> inline_decls;
    if (node->has_attr("style")) {
        inline_decls = parse_inline_style(node->attr("style"));
        uint32_t iseq = 0;
        for (const auto& d : inline_decls) {
            entries.push_back({d.important ? 4 : 2, 0, iseq++, d.property, d.value});
        }
    }

    std::stable_sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) {
        if (a.tier != b.tier) return a.tier < b.tier;
        if (a.spec != b.spec) return a.spec < b.spec;
        return a.order < b.order;
    });

    // Pass 1: resolve `color` first so `currentColor` on the same element sees it.
    for (const auto& e : entries) {
        if (!ascii_ieq(e.prop, "color")) continue;
        std::string_view v = trim_view(e.val);
        if (ascii_ieq(v, "inherit") || ascii_ieq(v, "currentColor")) continue;
        Color c;
        if (parse_css_color(v, c)) {
            st.current_color = c;
            if (st.fill_is_current) st.fill = c;
            if (st.stroke_is_current) st.stroke = c;
        }
    }

    // Pass 2: apply remaining paint, stroke, opacity, visibility, clip-path, and rule properties.
    for (const auto& e : entries) {
        std::string_view k = e.prop;
        std::string_view v = trim_view(e.val);
        if (ascii_ieq(k, "fill")) {
            parse_svg_paint(v, st.current_color, ctx, st.fill, st.fill_grad, st.has_fill, st.fill_is_current);
        } else if (ascii_ieq(k, "stroke")) {
            parse_svg_paint(v, st.current_color, ctx, st.stroke, st.stroke_grad, st.has_stroke, st.stroke_is_current);
        } else if (ascii_ieq(k, "stroke-width")) {
            float sw = st.stroke_w;
            if (!ascii_ieq(v, "inherit") && parse_float(v, sw)) st.stroke_w = std::max(0.0f, sw);
        } else if (ascii_ieq(k, "fill-rule")) {
            if (ascii_ieq(v, "evenodd")) st.evenodd = true;
            else if (ascii_ieq(v, "nonzero")) st.evenodd = false;
        } else if (ascii_ieq(k, "opacity")) {
            float o = 1.0f;
            if (!ascii_ieq(v, "inherit") && parse_float(v, o)) elem_opacity = std::clamp(o, 0.0f, 1.0f);
        } else if (ascii_ieq(k, "fill-opacity")) {
            float o = 1.0f;
            if (!ascii_ieq(v, "inherit") && parse_float(v, o)) st.fill_opacity = std::clamp(o, 0.0f, 1.0f);
        } else if (ascii_ieq(k, "stroke-opacity")) {
            float o = 1.0f;
            if (!ascii_ieq(v, "inherit") && parse_float(v, o)) st.stroke_opacity = std::clamp(o, 0.0f, 1.0f);
        } else if (ascii_ieq(k, "stroke-linecap")) {
            if (ascii_ieq(v, "round")) st.line_cap = LineCap::Round;
            else if (ascii_ieq(v, "square")) st.line_cap = LineCap::Square;
            else if (ascii_ieq(v, "butt")) st.line_cap = LineCap::Butt;
        } else if (ascii_ieq(k, "stroke-linejoin")) {
            if (ascii_ieq(v, "round")) st.round_join = true;
            else if (ascii_ieq(v, "miter") || ascii_ieq(v, "bevel")) st.round_join = false;
        } else if (ascii_ieq(k, "stroke-dasharray")) {
            parse_dasharray(v, st.stroke_dasharray);
        } else if (ascii_ieq(k, "stroke-dashoffset")) {
            float d = 0.0f;
            if (!ascii_ieq(v, "inherit") && parse_float(v, d)) st.stroke_dashoffset = d;
        } else if (ascii_ieq(k, "clip-path")) {
            if (ascii_ieq(v, "none")) clip_path_id = {};
            else clip_path_id = extract_url_or_ref_id(v);
        } else if (ascii_ieq(k, "display")) {
            display_none = ascii_ieq(v, "none");
        } else if (ascii_ieq(k, "visibility")) {
            if (ascii_ieq(v, "hidden") || ascii_ieq(v, "collapse")) st.visible = false;
            else if (ascii_ieq(v, "visible")) st.visible = true;
        }
    }
}

void compute_polys_bbox(const std::vector<Subpath>& polys,
                        float& min_x, float& min_y, float& max_x, float& max_y) {
    bool any = false;
    min_x = min_y = max_x = max_y = 0.0f;
    for (const auto& sp : polys) {
        for (const auto& pt : sp.pts) {
            if (!any) {
                min_x = max_x = pt.first;
                min_y = max_y = pt.second;
                any = true;
            } else {
                min_x = std::min(min_x, pt.first);
                min_y = std::min(min_y, pt.second);
                max_x = std::max(max_x, pt.first);
                max_y = std::max(max_y, pt.second);
            }
        }
    }
}

void build_rounded_rect(float x, float y, float rw, float rh, float rx, float ry,
                        std::vector<Subpath>& polys) {
    Subpath sp;
    sp.closed = true;
    if (rx <= 1e-4f || ry <= 1e-4f) {
        sp.pts = {{x, y}, {x + rw, y}, {x + rw, y + rh}, {x, y + rh}};
        polys.push_back(std::move(sp));
        return;
    }
    rx = std::min(rx, rw * 0.5f);
    ry = std::min(ry, rh * 0.5f);
    constexpr int kCorner = 6;
    auto add_arc = [&](float cx, float cy, float a0, float a1) {
        for (int k = 0; k <= kCorner; ++k) {
            float a = a0 + (a1 - a0) * (static_cast<float>(k) / kCorner);
            sp.pts.emplace_back(cx + std::cos(a) * rx, cy + std::sin(a) * ry);
        }
    };
    add_arc(x + rw - rx, y + ry,      -kSvgPi * 0.5f, 0.0f);
    add_arc(x + rw - rx, y + rh - ry,  0.0f,          kSvgPi * 0.5f);
    add_arc(x + rx,      y + rh - ry,  kSvgPi * 0.5f, kSvgPi);
    add_arc(x + rx,      y + ry,       kSvgPi,        kSvgPi * 1.5f);
    polys.push_back(std::move(sp));
}

void estimate_svg_bbox_rec(const Node* n, const Mat2D& xf, SvgContext& ctx,
                           bool& bounded, bool& has_any,
                           float& min_x, float& min_y, float& max_x, float& max_y,
                           float inherited_sw, int use_depth = 0, bool is_ref_root = false,
                           int tree_depth = 0) {
    if (!bounded || !n || !n->is_element() || use_depth > 8 || tree_depth > 128) return;
    if (!is_ref_root) {
        if (n->tag == "defs" || n->tag == "symbol" || n->tag == "title" || n->tag == "desc" ||
            n->tag == "metadata" || n->tag == "lineargradient" || n->tag == "radialgradient" ||
            n->tag == "clippath" || n->tag == "mask" || n->tag == "filter" || n->tag == "style" ||
            n->tag == "script")
            return;
    }

    Mat2D m = n->has_attr("transform") ? xf.mul(parse_transform(n->attr("transform"))) : xf;
    float sw = inherited_sw;
    if (n->has_attr("stroke-width")) {
        float v = sw;
        if (parse_float(n->attr("stroke-width"), v) && v >= 0.0f) sw = v;
    }
    const float pad = std::max(2.0f, sw * m.scale_factor() * 0.75f + 2.0f);

    auto expand_pt = [&](float lx, float ly) {
        auto [px, py] = m.apply(lx, ly);
        if (!has_any) {
            min_x = px - pad; max_x = px + pad;
            min_y = py - pad; max_y = py + pad;
            has_any = true;
        } else {
            min_x = std::min(min_x, px - pad);
            min_y = std::min(min_y, py - pad);
            max_x = std::max(max_x, px + pad);
            max_y = std::max(max_y, py + pad);
        }
    };
    auto expand_local_rect = [&](float x, float y, float rw, float rh) {
        expand_pt(x, y);
        expand_pt(x + rw, y);
        expand_pt(x + rw, y + rh);
        expand_pt(x, y + rh);
    };
    auto attr_f = [&](std::string_view k, float def = 0.0f) {
        float v = def;
        if (n->has_attr(k)) parse_float(n->attr(k), v);
        return v;
    };

    if (n->tag == "text") {
        bounded = false;
        return;
    } else if (n->tag == "use") {
        std::string_view href = n->has_attr("href") ? n->attr("href") : n->attr("xlink:href");
        std::string_view rid = extract_ref_id(href);
        if (const Node* ref = ctx.find_by_id(rid)) {
            float ux = attr_f("x"), uy = attr_f("y");
            Mat2D um = (ux != 0.0f || uy != 0.0f) ? m.mul(Mat2D{1, 0, 0, 1, ux, uy}) : m;
            if ((ref->tag == "symbol" || ref->tag == "svg") && ref->has_attr("viewbox")) {
                float vbx = 0, vby = 0, vbw = 0, vbh = 0;
                if (parse_viewbox(ref->attr("viewbox"), vbx, vby, vbw, vbh)) {
                    float uw = 0, uh = 0;
                    if (!n->has_attr("width") || !parse_svg_px_length(n->attr("width"), uw)) uw = vbw;
                    if (!n->has_attr("height") || !parse_svg_px_length(n->attr("height"), uh)) uh = vbh;
                    float sx = uw / vbw, sy = uh / vbh;
                    if (ascii_ieq(trim_view(ref->attr("preserveaspectratio")), "none")) {
                        um = um.mul(Mat2D{sx, 0, 0, sy, -vbx * sx, -vby * sy});
                    } else {
                        float s = std::min(sx, sy);
                        um = um.mul(Mat2D{s, 0, 0, s, (uw - vbw * s) * 0.5f - vbx * s, (uh - vbh * s) * 0.5f - vby * s});
                    }
                }
            }
            estimate_svg_bbox_rec(ref, um, ctx, bounded, has_any, min_x, min_y, max_x, max_y, sw, use_depth + 1, true, tree_depth + 1);
        }
        return;
    } else if (n->tag == "svg" && n != ctx.svg_root && !is_ref_root) {
        float nx = attr_f("x"), ny = attr_f("y");
        if (nx != 0.0f || ny != 0.0f) m = m.mul(Mat2D{1, 0, 0, 1, nx, ny});
        float vbx = 0, vby = 0, vbw = 0, vbh = 0;
        if (n->has_attr("viewbox") && parse_viewbox(n->attr("viewbox"), vbx, vby, vbw, vbh)) {
            float nw = 0, nh = 0;
            if (!n->has_attr("width") || !parse_svg_px_length(n->attr("width"), nw)) nw = vbw;
            if (!n->has_attr("height") || !parse_svg_px_length(n->attr("height"), nh)) nh = vbh;
            float s = std::min(nw / vbw, nh / vbh);
            m = m.mul(Mat2D{s, 0, 0, s, (nw - vbw * s) * 0.5f - vbx * s, (nh - vbh * s) * 0.5f - vby * s});
        }
    } else if (n->tag == "rect") {
        float rw = attr_f("width"), rh = attr_f("height");
        if (rw > 0.0f && rh > 0.0f) expand_local_rect(attr_f("x"), attr_f("y"), rw, rh);
    } else if (n->tag == "circle" || n->tag == "ellipse") {
        float cx = attr_f("cx"), cy = attr_f("cy");
        float rx = (n->tag == "circle") ? attr_f("r") : attr_f("rx");
        float ry = (n->tag == "circle") ? rx : attr_f("ry");
        if (rx > 0.0f && ry > 0.0f) expand_local_rect(cx - rx, cy - ry, rx * 2.0f, ry * 2.0f);
    } else if (n->tag == "line") {
        expand_pt(attr_f("x1"), attr_f("y1"));
        expand_pt(attr_f("x2"), attr_f("y2"));
    } else if (n->tag == "polygon" || n->tag == "polyline") {
        std::string_view pts_s = n->attr("points");
        size_t p = 0;
        auto next_f = [&](float& out) -> bool {
            while (p < pts_s.size() && (is_ascii_space(pts_s[p]) || pts_s[p] == ',')) ++p;
            size_t stp = p;
            while (p < pts_s.size() && !is_ascii_space(pts_s[p]) && pts_s[p] != ',') ++p;
            return p > stp && parse_float(pts_s.substr(stp, p - stp), out);
        };
        float px = 0, py = 0;
        while (next_f(px) && next_f(py)) expand_pt(px, py);
    } else if (n->tag == "path" && n->has_attr("d")) {
        std::vector<Subpath> tmp;
        parse_path_d(n->attr("d"), std::max(0.25f, m.scale_factor()), tmp);
        for (const auto& sp : tmp)
            for (const auto& pt : sp.pts) expand_pt(pt.first, pt.second);
    }

    for (const auto& ch : n->children) {
        estimate_svg_bbox_rec(ch.get(), m, ctx, bounded, has_any, min_x, min_y, max_x, max_y, sw, use_depth, false, tree_depth + 1);
        if (!bounded) return;
    }
}

void compute_clipped_layer_box(const Node* n, const Mat2D& xf, SvgContext& ctx,
                               int canvas_w, int canvas_h, float stroke_w, bool is_ref_root,
                               int& bx0, int& by0, int& bw, int& bh) {
    bool bounded = true, has_any = false;
    float min_x = 0, min_y = 0, max_x = 0, max_y = 0;
    estimate_svg_bbox_rec(n, xf, ctx, bounded, has_any, min_x, min_y, max_x, max_y, stroke_w, 0, is_ref_root, 0);
    if (!bounded) {
        bx0 = 0; by0 = 0; bw = canvas_w; bh = canvas_h;
        return;
    }
    if (!has_any) {
        bx0 = by0 = bw = bh = 0;
        return;
    }
    int x0 = std::clamp(static_cast<int>(std::floor(min_x)), 0, canvas_w);
    int y0 = std::clamp(static_cast<int>(std::floor(min_y)), 0, canvas_h);
    int x1 = std::clamp(static_cast<int>(std::ceil(max_x)), 0, canvas_w);
    int y1 = std::clamp(static_cast<int>(std::ceil(max_y)), 0, canvas_h);
    bx0 = x0; by0 = y0;
    bw = std::max(0, x1 - x0);
    bh = std::max(0, y1 - y0);
}

void render_svg_rec(const Node* n, const Mat2D& xf, SvgStyle st, SvgContext& ctx,
                    uint8_t* rgba, int w, int h, int use_depth = 0,
                    bool is_ref_root = false, bool skip_clip = false, bool skip_group_op = false,
                    int tree_depth = 0) {
    if (!n || !n->is_element() || use_depth > 8 || tree_depth > 128) return;

    if (!is_ref_root) {
        if (n->tag == "defs" || n->tag == "symbol" || n->tag == "title" || n->tag == "desc" ||
            n->tag == "metadata" || n->tag == "lineargradient" || n->tag == "radialgradient" ||
            n->tag == "clippath" || n->tag == "mask" || n->tag == "filter" || n->tag == "style" ||
            n->tag == "script")
            return;
    }

    const SvgStyle orig_st = st;
    bool display_none = false;
    float elem_opacity = 1.0f;
    std::string_view clip_path_id;
    apply_svg_style(n, st, ctx, display_none, elem_opacity, clip_path_id);
    if (display_none || elem_opacity <= 0.001f) return;

    Mat2D m = n->has_attr("transform") ? xf.mul(parse_transform(n->attr("transform"))) : xf;

    // SVG <clipPath> masking: clip offscreen layer & mask buffers tightly to element/clipPath bounding box
    if (!skip_clip && !clip_path_id.empty()) {
        if (const Node* cp = ctx.find_by_id(clip_path_id); cp && cp->tag == "clippath") {
            Mat2D clip_xf = m;
            if (cp->has_attr("clippathunits") &&
                ascii_ieq(trim_view(cp->attr("clippathunits")), "objectBoundingBox")) {
                clip_xf = m.mul(Mat2D{ctx.vb_w, 0.0f, 0.0f, ctx.vb_h, 0.0f, 0.0f});
            }
            int cx0 = 0, cy0 = 0, cw = w, ch = h;
            compute_clipped_layer_box(cp, clip_xf, ctx, w, h, 1.0f, true, cx0, cy0, cw, ch);
            int ex0 = 0, ey0 = 0, ew = w, eh = h;
            compute_clipped_layer_box(n, xf, ctx, w, h, st.stroke_w, is_ref_root, ex0, ey0, ew, eh);
            const int bx0 = std::max(cx0, ex0);
            const int by0 = std::max(cy0, ey0);
            const int bx1 = std::min(cx0 + cw, ex0 + ew);
            const int by1 = std::min(cy0 + ch, ey0 + eh);
            const int bw = bx1 - bx0;
            const int bh = by1 - by0;
            if (bw <= 0 || bh <= 0) return;

            std::vector<uint8_t> layer(static_cast<size_t>(bw) * static_cast<size_t>(bh) * 4u, 0);
            std::vector<uint8_t> mask(static_cast<size_t>(bw) * static_cast<size_t>(bh) * 4u, 0);
            SvgStyle mst;
            mst.fill = Color::white();
            mst.has_fill = true;
            mst.has_stroke = false;
            mst.opacity = 1.0f;
            mst.fill_opacity = 1.0f;
            const Mat2D shift{1.0f, 0.0f, 0.0f, 1.0f, -static_cast<float>(bx0), -static_cast<float>(by0)};
            render_svg_rec(cp, shift.mul(clip_xf), mst, ctx, mask.data(), bw, bh, use_depth + 1, true, true, true);
            render_svg_rec(n, shift.mul(xf), orig_st, ctx, layer.data(), bw, bh, use_depth + 1, is_ref_root, true, skip_group_op);
            composite_layer_rect(rgba, w, h, bx0, by0, layer.data(), bw, bh, 1.0f, mask.data());
            return;
        }
    }

    // SVG group / container opacity: clip offscreen buffer tightly to container bounding box
    const bool is_container = (n->tag == "g" || n->tag == "svg" || n->tag == "use" ||
                               n->tag == "symbol" || n->tag == "a" || !n->children.empty());
    if (!skip_group_op && elem_opacity < 0.999f) {
        if (is_container) {
            int bx0 = 0, by0 = 0, bw = w, bh = h;
            compute_clipped_layer_box(n, xf, ctx, w, h, st.stroke_w, is_ref_root, bx0, by0, bw, bh);
            if (bw <= 0 || bh <= 0) return;
            std::vector<uint8_t> gbuf(static_cast<size_t>(bw) * static_cast<size_t>(bh) * 4u, 0);
            SvgStyle child_st = orig_st;
            child_st.opacity = 1.0f;
            const Mat2D shift{1.0f, 0.0f, 0.0f, 1.0f, -static_cast<float>(bx0), -static_cast<float>(by0)};
            render_svg_rec(n, shift.mul(xf), child_st, ctx, gbuf.data(), bw, bh, use_depth + 1, is_ref_root, true, true);
            composite_layer_rect(rgba, w, h, bx0, by0, gbuf.data(), bw, bh, orig_st.opacity * elem_opacity);
            return;
        }
        st.opacity *= elem_opacity;
    }

    auto attr_f = [&](std::string_view k, float def = 0.0f) {
        float v = def;
        if (n->has_attr(k)) parse_float(n->attr(k), v);
        return v;
    };

    if (n->tag == "use") {
        std::string_view href = n->has_attr("href") ? n->attr("href") : n->attr("xlink:href");
        std::string_view rid = extract_ref_id(href);
        if (const Node* ref = ctx.find_by_id(rid)) {
            float ux = attr_f("x"), uy = attr_f("y");
            Mat2D um = (ux != 0.0f || uy != 0.0f) ? m.mul(Mat2D{1, 0, 0, 1, ux, uy}) : m;

            if ((ref->tag == "symbol" || ref->tag == "svg") && ref->has_attr("viewbox")) {
                float vbx = 0, vby = 0, vbw = 0, vbh = 0;
                if (parse_viewbox(ref->attr("viewbox"), vbx, vby, vbw, vbh)) {
                    float uw = 0, uh = 0;
                    bool has_uw = n->has_attr("width") && parse_svg_px_length(n->attr("width"), uw);
                    bool has_uh = n->has_attr("height") && parse_svg_px_length(n->attr("height"), uh);
                    if (!has_uw) uw = vbw;
                    if (!has_uh) uh = vbh;
                    float sx = uw / vbw, sy = uh / vbh;
                    bool stretch = ascii_ieq(trim_view(ref->attr("preserveaspectratio")), "none");
                    if (stretch) {
                        um = um.mul(Mat2D{sx, 0, 0, sy, -vbx * sx, -vby * sy});
                    } else {
                        float s = std::min(sx, sy);
                        float ox = (uw - vbw * s) * 0.5f - vbx * s;
                        float oy = (uh - vbh * s) * 0.5f - vby * s;
                        um = um.mul(Mat2D{s, 0, 0, s, ox, oy});
                    }
                }
            }
            render_svg_rec(ref, um, st, ctx, rgba, w, h, use_depth + 1, true, false, false);
        }
        return;
    }

    // Nested <svg> element (other than the root <svg> already transformed)
    if (n->tag == "svg" && n != ctx.svg_root && !is_ref_root) {
        float nx = attr_f("x"), ny = attr_f("y");
        if (nx != 0.0f || ny != 0.0f) m = m.mul(Mat2D{1, 0, 0, 1, nx, ny});
        float vbx = 0, vby = 0, vbw = 0, vbh = 0;
        if (n->has_attr("viewbox") && parse_viewbox(n->attr("viewbox"), vbx, vby, vbw, vbh)) {
            float nw = 0, nh = 0;
            bool has_nw = n->has_attr("width") && parse_svg_px_length(n->attr("width"), nw);
            bool has_nh = n->has_attr("height") && parse_svg_px_length(n->attr("height"), nh);
            if (!has_nw) nw = vbw;
            if (!has_nh) nh = vbh;
            float sx = nw / vbw, sy = nh / vbh;
            float s = std::min(sx, sy);
            float ox = (nw - vbw * s) * 0.5f - vbx * s;
            float oy = (nh - vbh * s) * 0.5f - vby * s;
            m = m.mul(Mat2D{s, 0, 0, s, ox, oy});
        }
    }

    float scale = m.scale_factor();
    std::vector<Subpath> polys;

    if (st.visible) {
        if (n->tag == "path" && n->has_attr("d")) {
            parse_path_d(n->attr("d"), scale, polys);
        } else if (n->tag == "rect") {
            float x = attr_f("x"), y = attr_f("y"), rw = attr_f("width"), rh = attr_f("height");
            if (rw > 0.0f && rh > 0.0f) {
                bool has_rx = n->has_attr("rx"), has_ry = n->has_attr("ry");
                float rx = has_rx ? std::max(0.0f, attr_f("rx")) : 0.0f;
                float ry = has_ry ? std::max(0.0f, attr_f("ry")) : 0.0f;
                if (has_rx && !has_ry) ry = rx;
                else if (has_ry && !has_rx) rx = ry;
                build_rounded_rect(x, y, rw, rh, rx, ry, polys);
            }
        } else if (n->tag == "circle" || n->tag == "ellipse") {
            float cx = attr_f("cx"), cy = attr_f("cy");
            float rx = (n->tag == "circle") ? attr_f("r") : attr_f("rx");
            float ry = (n->tag == "circle") ? rx : attr_f("ry");
            if (rx > 0.0f && ry > 0.0f) {
                float px_r = std::max(rx, ry) * scale;
                int segs = std::clamp(static_cast<int>(std::ceil(px_r * 1.5f)), 24, 96);
                Subpath sp;
                sp.closed = true;
                sp.pts.reserve(static_cast<size_t>(segs));
                for (int k = 0; k < segs; ++k) {
                    float a = 2.0f * kSvgPi * static_cast<float>(k) / static_cast<float>(segs);
                    sp.pts.emplace_back(cx + std::cos(a) * rx, cy + std::sin(a) * ry);
                }
                polys.push_back(std::move(sp));
            }
        } else if (n->tag == "polygon" || n->tag == "polyline") {
            std::string_view pts_s = n->attr("points");
            Subpath sp;
            sp.closed = (n->tag == "polygon");
            size_t p = 0;
            auto next_f = [&](float& out) -> bool {
                while (p < pts_s.size() && (is_ascii_space(pts_s[p]) || pts_s[p] == ',')) ++p;
                size_t stp = p;
                while (p < pts_s.size() && !is_ascii_space(pts_s[p]) && pts_s[p] != ',') ++p;
                return p > stp && parse_float(pts_s.substr(stp, p - stp), out);
            };
            float x = 0, y = 0;
            while (next_f(x) && next_f(y)) sp.pts.emplace_back(x, y);
            if (sp.pts.size() >= 2) polys.push_back(std::move(sp));
        } else if (n->tag == "line") {
            Subpath sp;
            sp.closed = false;
            sp.pts = {{attr_f("x1"), attr_f("y1")}, {attr_f("x2"), attr_f("y2")}};
            polys.push_back(std::move(sp));
        } else if (n->tag == "text" && ctx.fonts && st.has_fill) {
            std::string txt = std::string(trim_view(n->text_content()));
            if (!txt.empty()) {
                float tx = attr_f("x", 0.0f) + attr_f("dx", 0.0f);
                float ty = attr_f("y", 0.0f) + attr_f("dy", 0.0f);
                float fsz = 16.0f;
                if (n->has_attr("font-size")) parse_svg_px_length(n->attr("font-size"), fsz);
                fsz = std::clamp(fsz * std::max(0.25f, scale), 5.0f, 256.0f);
                int fw = 400;
                if (n->has_attr("font-weight")) {
                    std::string_view fws = n->attr("font-weight");
                    if (ascii_ieq(fws, "bold") || fws == "700" || fws == "800" || fws == "900") fw = 700;
                }
                auto pos = m.apply(tx, ty);
                float tw = ctx.fonts->measure_text(txt, FontFamily::Sans, fsz, fw, false);
                std::string_view anchor = n->attr("text-anchor");
                float pen_x = pos.first;
                if (ascii_ieq(anchor, "middle")) pen_x -= tw * 0.5f;
                else if (ascii_ieq(anchor, "end")) pen_x -= tw;
                float pen_y = pos.second;
                float eff_op = std::clamp(st.opacity * st.fill_opacity, 0.0f, 1.0f);
                utf8::decode(txt.data(), txt.size(), [&](uint32_t cp) {
                    if (cp == utf8::kInvalid) cp = utf8::kReplacement;
                    const GlyphBitmap& g = ctx.fonts->glyph(cp, FontFamily::Sans, fsz, fw, false);
                    int gx = static_cast<int>(std::round(pen_x)) + g.bearing_x;
                    int gy = static_cast<int>(std::round(pen_y)) - g.bearing_y;
                    for (int row = 0; row < g.height; ++row) {
                        int py = gy + row;
                        if (py < 0 || py >= h) continue;
                        for (int col = 0; col < g.width; ++col) {
                            int px = gx + col;
                            if (px < 0 || px >= w) continue;
                            uint8_t ga = g.alpha[static_cast<size_t>(row) * g.width + static_cast<size_t>(col)];
                            if (ga == 0) continue;
                            uint32_t sa = static_cast<uint32_t>(std::round(
                                (static_cast<float>(st.fill.a) * static_cast<float>(ga) * eff_op) / 255.0f));
                            if (sa == 0) continue;
                            uint8_t* dst = rgba + (static_cast<size_t>(py) * w + static_cast<size_t>(px)) * 4;
                            uint32_t da = dst[3], inv_sa = 255u - sa;
                            uint32_t oa = sa + (da * inv_sa + 127u) / 255u;
                            if (oa == 0) continue;
                            uint8_t sc[3] = {st.fill.r, st.fill.g, st.fill.b};
                            for (int c = 0; c < 3; ++c) {
                                uint32_t pm = sc[c] * sa + (dst[c] * da * inv_sa + 127u) / 255u;
                                dst[c] = static_cast<uint8_t>(std::min<uint32_t>(255u, (pm + oa / 2u) / oa));
                            }
                            dst[3] = static_cast<uint8_t>(std::min<uint32_t>(255u, oa));
                        }
                    }
                    pen_x += g.advance;
                });
            }
            return;
        }

        if (!polys.empty()) {
            float bx0 = 0, by0 = 0, bx1 = 0, by1 = 0;
            if ((st.has_fill && st.fill_grad) || (st.has_stroke && st.stroke_grad)) {
                compute_polys_bbox(polys, bx0, by0, bx1, by1);
            }

            std::vector<Subpath> stroke_src;
            if (st.has_stroke && st.stroke_w > 0.0f && !st.stroke_dasharray.empty()) {
                stroke_src = dash_polylines(polys, st.stroke_dasharray, st.stroke_dashoffset);
                for (auto& sp : stroke_src)
                    for (auto& pt : sp.pts) pt = m.apply(pt.first, pt.second);
            }

            for (auto& sp : polys)
                for (auto& pt : sp.pts) pt = m.apply(pt.first, pt.second);

            if (st.has_fill && n->tag != "line") {
                ResolvedGradient fill_g;
                const ResolvedGradient* fg = nullptr;
                if (st.fill_grad && resolve_gradient(st.fill_grad, m, bx0, by0, bx1, by1, st.current_color, ctx, fill_g)) {
                    fg = &fill_g;
                }
                raster_polys(rgba, w, h, polys, st.fill, st.opacity * st.fill_opacity, st.evenodd, fg);
            }
            if (st.has_stroke && st.stroke_w > 0.0f) {
                float eff_sw = st.stroke_w * std::max(0.25f, scale);
                ResolvedGradient stroke_g;
                const ResolvedGradient* sg = nullptr;
                if (st.stroke_grad && resolve_gradient(st.stroke_grad, m, bx0, by0, bx1, by1, st.current_color, ctx, stroke_g)) {
                    sg = &stroke_g;
                }
                const auto& stroke_polys = st.stroke_dasharray.empty() ? polys : stroke_src;
                stroke_polylines(rgba, w, h, stroke_polys, st.stroke, eff_sw,
                                 st.opacity * st.stroke_opacity, st.line_cap, st.round_join, sg);
            }
        }
    }

    for (const auto& ch : n->children)
        render_svg_rec(ch.get(), m, st, ctx, rgba, w, h, use_depth, false, false, false, tree_depth + 1);
}

} // namespace

bool rasterize_svg_node(const Node* svg_node, int target_w, int target_h, Color current_color,
                        Image& out, FontEngine* fonts) {
    if (!svg_node || !svg_node->is_element()) return false;

    float vbx = 0, vby = 0, vbw = 0, vbh = 0;
    bool has_vb = svg_node->has_attr("viewbox") && parse_viewbox(svg_node->attr("viewbox"), vbx, vby, vbw, vbh);
    if (!has_vb) {
        for (const auto& ch : svg_node->children) {
            if (ch->is_element() && ch->tag == "g" && ch->has_attr("viewbox") &&
                parse_viewbox(ch->attr("viewbox"), vbx, vby, vbw, vbh)) {
                has_vb = true;
                break;
            }
        }
    }

    float attr_w = 0, attr_h = 0;
    bool has_aw = svg_node->has_attr("width") && parse_svg_px_length(svg_node->attr("width"), attr_w);
    bool has_ah = svg_node->has_attr("height") && parse_svg_px_length(svg_node->attr("height"), attr_h);

    if (!has_vb) {
        vbw = has_aw ? attr_w : 24.0f;
        vbh = has_ah ? attr_h : 24.0f;
    }

    int w = 0, h = 0;
    if (target_w > 0 && target_h > 0) {
        w = target_w;
        h = target_h;
    } else if (target_w > 0) {
        w = target_w;
        h = static_cast<int>(std::round(static_cast<float>(target_w) * vbh / vbw));
    } else if (target_h > 0) {
        h = target_h;
        w = static_cast<int>(std::round(static_cast<float>(target_h) * vbw / vbh));
    } else {
        float iw = has_aw ? attr_w : vbw;
        float ih = has_ah ? attr_h : vbh;
        if (iw > 1024.0f || ih > 1024.0f) {
            float down = 1024.0f / std::max(iw, ih);
            iw *= down;
            ih *= down;
        }
        w = static_cast<int>(std::round(iw));
        h = static_cast<int>(std::round(ih));
    }
    w = std::clamp(w, 1, 1024);
    h = std::clamp(h, 1, 1024);

    out.width = w;
    out.height = h;
    out.svg_ratio_only = (has_vb && !has_aw && !has_ah);
    out.rgba.assign(static_cast<size_t>(w) * h * 4u, 0);

    float sx = static_cast<float>(w) / vbw;
    float sy = static_cast<float>(h) / vbh;
    bool stretch = ascii_ieq(trim_view(svg_node->attr("preserveaspectratio")), "none");
    Mat2D root_xf;
    if (stretch) {
        root_xf = {sx, 0, 0, sy, -vbx * sx, -vby * sy};
    } else {
        float s = std::min(sx, sy);
        float ox = (static_cast<float>(w) - vbw * s) * 0.5f - vbx * s;
        float oy = (static_cast<float>(h) - vbh * s) * 0.5f - vby * s;
        root_xf = {s, 0, 0, s, ox, oy};
    }

    SvgContext ctx;
    ctx.svg_root = svg_node;
    ctx.fonts = fonts;
    ctx.vb_w = vbw;
    ctx.vb_h = vbh;
    const Node* dr = svg_node;
    while (dr->parent) dr = dr->parent;
    ctx.doc_root = dr;
    ctx.index_tree(svg_node, true);

    SvgStyle root_st;
    root_st.current_color = current_color;
    root_st.fill = current_color;
    root_st.has_fill = true;
    root_st.fill_is_current = true;
    render_svg_rec(svg_node, root_xf, root_st, ctx, out.rgba.data(), w, h);
    return true;
}

bool decode_svg(std::string_view svg_xml, int target_w, int target_h, Color current_color,
                Image& out, FontEngine* fonts) {
    auto doc = parse_html(svg_xml);
    if (!doc) return false;
    auto svgs = doc->get_elements_by_tag("svg");
    if (svgs.empty()) return false;
    return rasterize_svg_node(svgs[0], target_w, target_h, current_color, out, fonts);
}

} // namespace brwsr
