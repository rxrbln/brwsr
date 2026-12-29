// Dependency-free SVG 1.1/2 vector path & shape rasterizer (4x oversampled AA)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/svg.h"
#include "core/str.h"
#include "css/css.h"
#include "html/parser.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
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
};

struct SvgStyle {
    Color fill = Color::black();
    bool  has_fill = true;
    bool  evenodd = false;
    Color stroke = Color::clear();
    bool  has_stroke = false;
    float stroke_w = 1.0f;
    float opacity = 1.0f;
};

struct Edge {
    float x0, y0, x1, y1;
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

void raster_polys(uint8_t* rgba, int w, int h,
                  const std::vector<std::vector<std::pair<float, float>>>& polys,
                  Color color, float opacity, bool evenodd) {
    uint8_t base_a = clamp_u8(static_cast<float>(color.a) * opacity);
    if (base_a == 0 || polys.empty()) return;

    std::vector<Edge> edges;
    float min_y = static_cast<float>(h), max_y = 0.0f;
    for (const auto& poly : polys) {
        if (poly.size() < 3) continue;
        for (size_t i = 0; i < poly.size(); ++i) {
            const auto& p0 = poly[i];
            const auto& p1 = poly[(i + 1) % poly.size()];
            if (std::fabs(p1.second - p0.second) < 1e-5f) continue;
            min_y = std::min({min_y, p0.second, p1.second});
            max_y = std::max({max_y, p0.second, p1.second});
            if (p0.second < p1.second) edges.push_back({p0.first, p0.second, p1.first, p1.second, 1});
            else edges.push_back({p1.first, p1.second, p0.first, p0.second, -1});
        }
    }
    if (edges.empty()) return;

    int y0 = std::max(0, static_cast<int>(std::floor(min_y)));
    int y1 = std::min(h, static_cast<int>(std::ceil(max_y)) + 1);
    constexpr int kSub = 4;
    std::vector<std::pair<float, int>> xs;
    std::vector<float> cov(static_cast<size_t>(w), 0.0f);

    for (int y = y0; y < y1; ++y) {
        std::fill(cov.begin(), cov.end(), 0.0f);
        for (int s = 0; s < kSub; ++s) {
            float sy = static_cast<float>(y) + (static_cast<float>(s) + 0.5f) / kSub;
            xs.clear();
            for (const auto& e : edges) {
                if (sy >= e.y0 && sy < e.y1) {
                    float t = (sy - e.y0) / (e.y1 - e.y0);
                    xs.emplace_back(e.x0 + t * (e.x1 - e.x0), e.dir);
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
        for (int x = 0; x < w; ++x) {
            if (cov[static_cast<size_t>(x)] > 0.0f) {
                float c = std::clamp(cov[static_cast<size_t>(x)] / kSub, 0.0f, 1.0f);
                blend_px(row + static_cast<size_t>(x) * 4u, color, clamp_u8(static_cast<float>(base_a) * c));
            }
        }
    }
}

void stroke_polylines(uint8_t* rgba, int w, int h,
                      const std::vector<std::vector<std::pair<float, float>>>& polys,
                      bool closed, Color color, float stroke_w, float opacity) {
    if (stroke_w <= 0.0f || color.transparent() || opacity <= 0.0f) return;
    float hw = std::max(0.5f, stroke_w * 0.5f);
    std::vector<std::vector<std::pair<float, float>>> quads;
    for (const auto& poly : polys) {
        if (poly.size() < 2) continue;
        size_t n = closed ? poly.size() : (poly.size() - 1);
        for (size_t i = 0; i < n; ++i) {
            auto p0 = poly[i], p1 = poly[(i + 1) % poly.size()];
            float dx = p1.first - p0.first, dy = p1.second - p0.second;
            float len = std::sqrt(dx * dx + dy * dy);
            if (len < 1e-4f) continue;
            float nx = -dy / len * hw, ny = dx / len * hw;
            quads.push_back({{p0.first + nx, p0.second + ny}, {p1.first + nx, p1.second + ny},
                             {p1.first - nx, p1.second - ny}, {p0.first - nx, p0.second - ny}});
        }
    }
    raster_polys(rgba, w, h, quads, color, opacity, false);
}

void flatten_cubic(float x0, float y0, float x1, float y1, float x2, float y2, float x3, float y3,
                   std::vector<std::pair<float, float>>& out, int depth = 0) {
    float dx = x3 - x0, dy = y3 - y0;
    float d2 = std::fabs((x1 - x3) * dy - (y1 - y3) * dx);
    float d3 = std::fabs((x2 - x3) * dy - (y2 - y3) * dx);
    if (depth >= 7 || (d2 + d3) * (d2 + d3) <= 0.15f * (dx * dx + dy * dy + 1e-4f)) {
        out.emplace_back(x3, y3);
        return;
    }
    float x01 = (x0 + x1) * 0.5f, y01 = (y0 + y1) * 0.5f;
    float x12 = (x1 + x2) * 0.5f, y12 = (y1 + y2) * 0.5f;
    float x23 = (x2 + x3) * 0.5f, y23 = (y2 + y3) * 0.5f;
    float x012 = (x01 + x12) * 0.5f, y012 = (y01 + y12) * 0.5f;
    float x123 = (x12 + x23) * 0.5f, y123 = (y12 + y23) * 0.5f;
    float xm = (x012 + x123) * 0.5f, ym = (y012 + y123) * 0.5f;
    flatten_cubic(x0, y0, x01, y01, x012, y012, xm, ym, out, depth + 1);
    flatten_cubic(xm, ym, x123, y123, x23, y23, x3, y3, out, depth + 1);
}

void flatten_quad(float x0, float y0, float x1, float y1, float x2, float y2,
                  std::vector<std::pair<float, float>>& out, int depth = 0) {
    float mx = (x0 + x2) * 0.5f, my = (y0 + y2) * 0.5f;
    float dx = x1 - mx, dy = y1 - my;
    if (depth >= 7 || dx * dx + dy * dy <= 0.12f) {
        out.emplace_back(x2, y2);
        return;
    }
    float x01 = (x0 + x1) * 0.5f, y01 = (y0 + y1) * 0.5f;
    float x12 = (x1 + x2) * 0.5f, y12 = (y1 + y2) * 0.5f;
    float xm = (x01 + x12) * 0.5f, ym = (y01 + y12) * 0.5f;
    flatten_quad(x0, y0, x01, y01, xm, ym, out, depth + 1);
    flatten_quad(xm, ym, x12, y12, x2, y2, out, depth + 1);
}

void flatten_arc(float x1, float y1, float rx, float ry, float rot_deg, bool large_arc, bool sweep,
                 float x2, float y2, std::vector<std::pair<float, float>>& out) {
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

    int segs = std::max(4, static_cast<int>(std::ceil(std::fabs(dtheta) / (kSvgPi / 8.0f))));
    for (int i = 1; i <= segs; ++i) {
        float t = theta1 + dtheta * (static_cast<float>(i) / segs);
        float px = rx * std::cos(t), py = ry * std::sin(t);
        out.emplace_back(cp * px - sp * py + cx, sp * px + cp * py + cy);
    }
}

void parse_path_d(std::string_view d, std::vector<std::vector<std::pair<float, float>>>& polys) {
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
        std::string tmp(d.substr(start, i - start));
        out = std::strtof(tmp.c_str(), nullptr);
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
    std::vector<std::pair<float, float>> cur;
    auto flush = [&]() {
        if (cur.size() >= 2) polys.push_back(std::move(cur));
        cur.clear();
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
            if (!cur.empty()) { cur.emplace_back(sx, sy); flush(); }
            cx = sx; cy = sy;
            prev_cmd = up; cmd = 0;
            continue;
        }
        if (up == 'M') {
            float x = 0, y = 0;
            if (!read_num(x) || !read_num(y)) break;
            flush();
            cx = rel ? (cx + x) : x;
            cy = rel ? (cy + y) : y;
            sx = cx; sy = cy;
            cur.emplace_back(cx, cy);
            cmd = rel ? 'l' : 'L';
            prev_cmd = 'M';
        } else if (up == 'L') {
            float x = 0, y = 0;
            if (!read_num(x) || !read_num(y)) break;
            cx = rel ? (cx + x) : x;
            cy = rel ? (cy + y) : y;
            cur.emplace_back(cx, cy);
            prev_cmd = 'L';
        } else if (up == 'H') {
            float x = 0;
            if (!read_num(x)) break;
            cx = rel ? (cx + x) : x;
            cur.emplace_back(cx, cy);
            prev_cmd = 'H';
        } else if (up == 'V') {
            float y = 0;
            if (!read_num(y)) break;
            cy = rel ? (cy + y) : y;
            cur.emplace_back(cx, cy);
            prev_cmd = 'V';
        } else if (up == 'C') {
            float x1 = 0, y1 = 0, x2 = 0, y2 = 0, x = 0, y = 0;
            if (!read_num(x1) || !read_num(y1) || !read_num(x2) || !read_num(y2) || !read_num(x) || !read_num(y)) break;
            if (rel) { x1 += cx; y1 += cy; x2 += cx; y2 += cy; x += cx; y += cy; }
            flatten_cubic(cx, cy, x1, y1, x2, y2, x, y, cur);
            px2 = x2; py2 = y2; cx = x; cy = y;
            prev_cmd = 'C';
        } else if (up == 'S') {
            float x2 = 0, y2 = 0, x = 0, y = 0;
            if (!read_num(x2) || !read_num(y2) || !read_num(x) || !read_num(y)) break;
            float x1 = (prev_cmd == 'C' || prev_cmd == 'S') ? (2 * cx - px2) : cx;
            float y1 = (prev_cmd == 'C' || prev_cmd == 'S') ? (2 * cy - py2) : cy;
            if (rel) { x2 += cx; y2 += cy; x += cx; y += cy; }
            flatten_cubic(cx, cy, x1, y1, x2, y2, x, y, cur);
            px2 = x2; py2 = y2; cx = x; cy = y;
            prev_cmd = 'S';
        } else if (up == 'Q') {
            float x1 = 0, y1 = 0, x = 0, y = 0;
            if (!read_num(x1) || !read_num(y1) || !read_num(x) || !read_num(y)) break;
            if (rel) { x1 += cx; y1 += cy; x += cx; y += cy; }
            flatten_quad(cx, cy, x1, y1, x, y, cur);
            px2 = x1; py2 = y1; cx = x; cy = y;
            prev_cmd = 'Q';
        } else if (up == 'T') {
            float x = 0, y = 0;
            if (!read_num(x) || !read_num(y)) break;
            float x1 = (prev_cmd == 'Q' || prev_cmd == 'T') ? (2 * cx - px2) : cx;
            float y1 = (prev_cmd == 'Q' || prev_cmd == 'T') ? (2 * cy - py2) : cy;
            if (rel) { x += cx; y += cy; }
            flatten_quad(cx, cy, x1, y1, x, y, cur);
            px2 = x1; py2 = y1; cx = x; cy = y;
            prev_cmd = 'T';
        } else if (up == 'A') {
            float rx = 0, ry = 0, rot = 0, x = 0, y = 0;
            bool la = false, sw = false;
            if (!read_num(rx) || !read_num(ry) || !read_num(rot) || !read_flag(la) || !read_flag(sw) || !read_num(x) || !read_num(y)) break;
            if (rel) { x += cx; y += cy; }
            flatten_arc(cx, cy, rx, ry, rot, la, sw, x, y, cur);
            cx = x; cy = y;
            prev_cmd = 'A';
        } else {
            break;
        }
    }
    flush();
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
                Mat2D t1{1,0,0,1,v[1],v[2]}, r{co,si,-si,co,0,0}, t2{1,0,0,1,-v[1],-v[2]};
                t = t1.mul(r).mul(t2);
            } else {
                t = {co, si, -si, co, 0, 0};
            }
        } else if (ascii_ieq(fn, "matrix") && cnt == 6) {
            t = {v[0], v[1], v[2], v[3], v[4], v[5]};
        }
        m = m.mul(t);
    }
    return m;
}

bool parse_svg_paint(std::string_view val, Color current_color, Color& out, bool& enabled) {
    val = trim_view(val);
    if (val.empty()) return false;
    if (ascii_ieq(val, "none")) { enabled = false; return true; }
    if (ascii_ieq(val, "currentColor")) { out = current_color; enabled = true; return true; }
    if (ascii_istarts_with(val, "url(")) {
        // Fallback color after url(#grad) if present, else currentColor
        size_t close = val.find(')');
        if (close != std::string_view::npos) {
            std::string_view rest = trim_view(val.substr(close + 1));
            Color c;
            if (!rest.empty() && parse_css_color(rest, c)) { out = c; enabled = true; return true; }
        }
        out = current_color;
        enabled = true;
        return true;
    }
    Color c;
    if (parse_css_color(val, c)) { out = c; enabled = true; return true; }
    return false;
}

void apply_svg_style(const Node* node, SvgStyle& st, Color current_color) {
    auto apply_kv = [&](std::string_view k, std::string_view v) {
        if (ascii_ieq(k, "fill")) parse_svg_paint(v, current_color, st.fill, st.has_fill);
        else if (ascii_ieq(k, "stroke")) parse_svg_paint(v, current_color, st.stroke, st.has_stroke);
        else if (ascii_ieq(k, "stroke-width")) parse_float(v, st.stroke_w);
        else if (ascii_ieq(k, "fill-rule")) st.evenodd = ascii_ieq(trim_view(v), "evenodd");
        else if (ascii_ieq(k, "opacity")) { float o = 1; if (parse_float(v, o)) st.opacity *= std::clamp(o, 0.0f, 1.0f); }
        else if (ascii_ieq(k, "fill-opacity")) { float o = 1; if (parse_float(v, o)) st.fill.a = clamp_u8(st.fill.a * std::clamp(o, 0.0f, 1.0f)); }
    };
    for (const auto& kv : node->attrs) apply_kv(kv.first, kv.second);
    if (node->has_attr("style")) {
        for (const auto& d : parse_inline_style(node->attr("style"))) apply_kv(d.property, d.value);
    }
}

void render_svg_rec(const Node* n, const Mat2D& xf, SvgStyle st, Color current_color,
                    uint8_t* rgba, int w, int h) {
    if (!n || !n->is_element()) return;
    if (n->tag == "defs" || n->tag == "title" || n->tag == "desc" || n->tag == "metadata" ||
        n->tag == "lineargradient" || n->tag == "radialgradient" || n->tag == "clippath" || n->tag == "style")
        return;

    Mat2D m = n->has_attr("transform") ? xf.mul(parse_transform(n->attr("transform"))) : xf;
    apply_svg_style(n, st, current_color);

    std::vector<std::vector<std::pair<float, float>>> polys;
    bool closed = true;

    auto attr_f = [&](std::string_view k, float def = 0.0f) {
        float v = def;
        if (n->has_attr(k)) parse_float(n->attr(k), v);
        return v;
    };

    if (n->tag == "path" && n->has_attr("d")) {
        parse_path_d(n->attr("d"), polys);
    } else if (n->tag == "rect") {
        float x = attr_f("x"), y = attr_f("y"), rw = attr_f("width"), rh = attr_f("height");
        if (rw > 0 && rh > 0)
            polys.push_back({{x, y}, {x + rw, y}, {x + rw, y + rh}, {x, y + rh}});
    } else if (n->tag == "circle" || n->tag == "ellipse") {
        float cx = attr_f("cx"), cy = attr_f("cy");
        float rx = (n->tag == "circle") ? attr_f("r") : attr_f("rx");
        float ry = (n->tag == "circle") ? rx : attr_f("ry");
        if (rx > 0 && ry > 0) {
            std::vector<std::pair<float, float>> pts;
            constexpr int kN = 28;
            pts.reserve(kN);
            for (int k = 0; k < kN; ++k) {
                float a = 2.0f * kSvgPi * static_cast<float>(k) / kN;
                pts.emplace_back(cx + std::cos(a) * rx, cy + std::sin(a) * ry);
            }
            polys.push_back(std::move(pts));
        }
    } else if (n->tag == "polygon" || n->tag == "polyline") {
        closed = (n->tag == "polygon");
        std::string_view pts_s = n->attr("points");
        std::vector<std::pair<float, float>> pts;
        size_t p = 0;
        auto next_f = [&](float& out) -> bool {
            while (p < pts_s.size() && (is_ascii_space(pts_s[p]) || pts_s[p] == ',')) ++p;
            size_t stp = p;
            while (p < pts_s.size() && !is_ascii_space(pts_s[p]) && pts_s[p] != ',') ++p;
            return p > stp && parse_float(pts_s.substr(stp, p - stp), out);
        };
        float x = 0, y = 0;
        while (next_f(x) && next_f(y)) pts.emplace_back(x, y);
        if (pts.size() >= 2) polys.push_back(std::move(pts));
    } else if (n->tag == "line") {
        closed = false;
        polys.push_back({{attr_f("x1"), attr_f("y1")}, {attr_f("x2"), attr_f("y2")}});
    }

    if (!polys.empty()) {
        for (auto& poly : polys)
            for (auto& pt : poly) pt = m.apply(pt.first, pt.second);
        if (st.has_fill && closed) raster_polys(rgba, w, h, polys, st.fill, st.opacity, st.evenodd);
        if (st.has_stroke) {
            float scale = std::sqrt(std::fabs(m.a * m.d - m.b * m.c));
            stroke_polylines(rgba, w, h, polys, closed, st.stroke, st.stroke_w * std::max(0.25f, scale), st.opacity);
        }
    }

    for (const auto& ch : n->children)
        render_svg_rec(ch.get(), m, st, current_color, rgba, w, h);
}

} // namespace

bool rasterize_svg_node(const Node* svg_node, int target_w, int target_h, Color current_color, Image& out) {
    if (!svg_node || !svg_node->is_element()) return false;

    float vbx = 0, vby = 0, vbw = 0, vbh = 0;
    if (svg_node->has_attr("viewbox")) {
        std::string_view vb = svg_node->attr("viewbox");
        float vals[4]{};
        int cnt = 0;
        size_t p = 0;
        while (p < vb.size() && cnt < 4) {
            while (p < vb.size() && (is_ascii_space(vb[p]) || vb[p] == ',')) ++p;
            size_t s = p;
            while (p < vb.size() && !is_ascii_space(vb[p]) && vb[p] != ',') ++p;
            if (p > s && parse_float(vb.substr(s, p - s), vals[cnt])) ++cnt;
        }
        if (cnt == 4 && vals[2] > 0 && vals[3] > 0) {
            vbx = vals[0]; vby = vals[1]; vbw = vals[2]; vbh = vals[3];
        }
    }

    float attr_w = 0, attr_h = 0;
    if (svg_node->has_attr("width")) parse_float(svg_node->attr("width"), attr_w);
    if (svg_node->has_attr("height")) parse_float(svg_node->attr("height"), attr_h);

    if (vbw <= 0) vbw = (attr_w > 0) ? attr_w : 24.0f;
    if (vbh <= 0) vbh = (attr_h > 0) ? attr_h : 24.0f;

    int w = (target_w > 0) ? target_w : static_cast<int>(std::round(attr_w > 0 ? attr_w : vbw));
    int h = (target_h > 0) ? target_h : static_cast<int>(std::round(attr_h > 0 ? attr_h : vbh));
    w = std::clamp(w, 1, 1024);
    h = std::clamp(h, 1, 1024);

    out.width = w;
    out.height = h;
    out.rgba.assign(static_cast<size_t>(w) * h * 4u, 0);

    float sx = static_cast<float>(w) / vbw;
    float sy = static_cast<float>(h) / vbh;
    float s = std::min(sx, sy);
    float ox = (static_cast<float>(w) - vbw * s) * 0.5f - vbx * s;
    float oy = (static_cast<float>(h) - vbh * s) * 0.5f - vby * s;

    Mat2D root_xf{s, 0, 0, s, ox, oy};
    SvgStyle root_st;
    root_st.fill = current_color;
    render_svg_rec(svg_node, root_xf, root_st, current_color, out.rgba.data(), w, h);
    return true;
}

bool decode_svg(std::string_view svg_xml, int target_w, int target_h, Color current_color, Image& out) {
    auto doc = parse_html(svg_xml);
    if (!doc) return false;
    auto svgs = doc->get_elements_by_tag("svg");
    if (svgs.empty()) return false;
    return rasterize_svg_node(svgs[0], target_w, target_h, current_color, out);
}

} // namespace brwsr
