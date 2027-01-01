// Vector paths shared by SVG and canvas: parsing, flattening, stroking and coverage
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/path_raster.h"
#include "core/str.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace brwsr {

namespace {

constexpr float kPi = 3.14159265358979323846f;

using Pt = std::pair<double, double>;

float finite_coord(double v) {
    return static_cast<float>(v > -1e8 ? std::min(v, 1e8) : (v <= -1e8 ? -1e8 : 0.0));
}

// Cuts the lines into dashes. `lo`/`hi` bound the area where dashes are needed.
std::vector<Subpath> dash_polylines(const std::vector<Subpath>& polys, const StrokeStyle& style, Pt lo, Pt hi) {
    constexpr size_t kMaxDashes = 1u << 20; // more would not be distinguishable from a solid line
    double period = 0.0;
    for (float v : style.dash) period += v;
    if (!(period > 0.0) || !std::isfinite(period)) return polys;
    const size_t parts = style.dash.size();

    std::vector<Subpath> out;
    for (const auto& sp : polys) {
        if (sp.pts.size() < 2) continue;
        // Position in the pattern where this subpath starts.
        double phase = std::fmod(static_cast<double>(style.dash_offset), period * (parts & 1u ? 2.0 : 1.0));
        if (phase < 0.0) phase += period * (parts & 1u ? 2.0 : 1.0);
        size_t idx = 0;
        while (phase >= style.dash[idx % parts] && idx < parts * 2u) phase -= style.dash[idx++ % parts];
        double left = style.dash[idx % parts] - phase;

        Subpath cur;
        auto flush = [&]() {
            if (cur.pts.size() >= 2) out.push_back(std::move(cur));
            cur = Subpath{};
        };
        const size_t nsegs = sp.closed ? sp.pts.size() : sp.pts.size() - 1;
        for (size_t i = 0; i < nsegs; ++i) {
            const auto& p0 = sp.pts[i];
            const auto& p1 = sp.pts[(i + 1) % sp.pts.size()];
            const double dx = static_cast<double>(p1.first) - p0.first, dy = static_cast<double>(p1.second) - p0.second;
            const double len = std::hypot(dx, dy);
            if (!(len > 1e-9)) continue;
            const double ux = dx / len, uy = dy / len;
            // Part of the segment that may be visible.
            double in = 0.0, end = len;
            auto cut = [&](double p, double u, double a, double b) {
                if (std::fabs(u) < 1e-12) { if (p < a || p > b) end = -1.0; return; }
                const double t0 = (a - p) / u, t1 = (b - p) / u;
                in = std::max(in, std::min(t0, t1));
                end = std::min(end, std::max(t0, t1));
            };
            cut(p0.first, ux, lo.first, hi.first);
            cut(p0.second, uy, lo.second, hi.second);

            double pos = 0.0;
            // Moves over whole periods without drawing them; the pattern is the same afterwards.
            auto skip_to = [&](double target) {
                const double full = period * (parts & 1u ? 2.0 : 1.0);
                const double n = std::floor((target - pos) / full);
                if (n < 1.0) return;
                flush();
                pos += n * full;
            };
            if (end < in) skip_to(len);
            else skip_to(in);
            auto at = [&](double t) {
                return std::pair<float, float>{static_cast<float>(p0.first + ux * t), static_cast<float>(p0.second + uy * t)};
            };
            while (pos < len) {
                if (end >= in && pos > end) skip_to(len);
                const bool on = (idx & 1u) == 0u;
                const double take = std::min(left, len - pos);
                if (on) {
                    if (cur.pts.empty()) cur.pts.push_back(at(pos));
                    // A dash of no length still needs a direction for its caps.
                    const auto& p = cur.pts.front();
                    const double tiny = style.width * 1e-3 + std::max(std::fabs(p.first), std::fabs(p.second)) * 1e-6;
                    cur.pts.push_back(at(pos + (take > 0.0 ? take : tiny)));
                }
                pos += take;
                left -= take;
                if (left <= 0.0) {
                    flush();
                    ++idx;
                    left = style.dash[idx % parts];
                    if (out.size() > kMaxDashes) return polys;
                }
            }
        }
        flush();
    }
    return out;
}

// Collects the polygons of a stroke and moves them to pixels.
class Stroker {
public:
    Stroker(const StrokeStyle& st, const Affine& to_px, std::vector<Subpath>& out)
        : _st(st), _xf(to_px), _out(out), _hw(st.width * 0.5) {
        const double scale = std::max(1e-6f, to_px.max_scale());
        _tol = 0.1 / scale;
        _r_px = static_cast<float>(_hw * scale);
    }

    void line(const Subpath& sp) {
        std::vector<Pt> v;
        for (const auto& p : sp.pts)
            if (v.empty() || std::hypot(p.first - v.back().first, p.second - v.back().second) > 1e-9) v.emplace_back(p.first, p.second);
        bool closed = sp.closed;
        if (closed && v.size() > 1 && std::hypot(v[0].first - v.back().first, v[0].second - v.back().second) <= 1e-9) v.pop_back();
        if (v.size() < 2) {
            if (v.empty() || sp.pts.size() < 2) return;
            if (_st.cap == LineCap::Round) fan(v[0], {_hw, 0.0}, 2.0 * kPi);
            else if (_st.cap == LineCap::Square) {
                const auto [x, y] = v[0];
                put({{x - _hw, y - _hw}, {x - _hw, y + _hw}, {x + _hw, y + _hw}, {x + _hw, y - _hw}});
            }
            return;
        }
        const size_t n = closed ? v.size() : v.size() - 1;
        std::vector<Pt> u(n);
        std::vector<double> len(n);
        for (size_t i = 0; i < n; ++i) {
            const Pt& a = v[i];
            const Pt& b = v[(i + 1) % v.size()];
            len[i] = std::hypot(b.first - a.first, b.second - a.second);
            u[i] = {(b.first - a.first) / len[i], (b.second - a.second) / len[i]};
        }
        // Consecutive segments that meet cleanly form one strip; other corners get a join polygon.
        auto smooth = [&](size_t i, size_t j) {
            const double c = u[i].first * u[j].first + u[i].second * u[j].second;
            if (c <= 0.0) return false;
            const double t = std::sqrt((1.0 - std::min(c, 1.0)) / (1.0 + c)); // tan of half the turn
            if (_hw * t > 0.5 * std::min(len[i], len[j])) return false;
            const double ratio = std::sqrt(1.0 + t * t);
            return _hw * (ratio - 1.0) <= _tol || (_st.join == LineJoin::Miter && ratio <= _st.miter_limit);
        };
        auto normal = [&](size_t i) { return Pt{-u[i].second * _hw, u[i].first * _hw}; };
        auto corner = [&](size_t i, size_t j) {
            const double c = u[i].first * u[j].first + u[i].second * u[j].second;
            const Pt a = normal(i), b = normal(j);
            return Pt{(a.first + b.first) / (1.0 + c), (a.second + b.second) / (1.0 + c)};
        };
        std::vector<Pt> left, right;
        auto add = [&](const Pt& p, const Pt& o) {
            left.emplace_back(p.first + o.first, p.second + o.second);
            right.emplace_back(p.first - o.first, p.second - o.second);
        };
        auto end_strip = [&]() {
            left.insert(left.end(), right.rbegin(), right.rend());
            put(left);
            left.clear();
            right.clear();
        };
        const bool seam = closed && smooth(n - 1, 0);
        add(v[0], seam ? corner(n - 1, 0) : normal(0));
        for (size_t i = 0; i < n; ++i) {
            const Pt& p = v[(i + 1) % v.size()];
            if (i + 1 == n) {
                add(p, seam ? corner(i, 0) : normal(i));
                end_strip();
                if (closed && !seam) join(p, u[i], u[0]);
                break;
            }
            if (smooth(i, i + 1)) {
                add(p, corner(i, i + 1));
                continue;
            }
            add(p, normal(i));
            end_strip();
            join(p, u[i], u[i + 1]);
            add(p, normal(i + 1));
        }
        if (closed) return;
        cap(v.front(), {-u.front().first, -u.front().second});
        cap(v.back(), u.back());
    }

private:
    // Pie of `sweep` radians that starts at offset `from`.
    void fan(const Pt& p, const Pt& from, double sweep) {
        const int segs = arc_segments(_r_px, static_cast<float>(sweep));
        std::vector<Pt> poly;
        if (std::fabs(sweep) < 6.0) poly.push_back(p);
        for (int i = 0; i <= segs; ++i) {
            const double t = sweep * i / segs, c = std::cos(t), s = std::sin(t);
            poly.emplace_back(p.first + from.first * c - from.second * s, p.second + from.first * s + from.second * c);
        }
        put(poly);
    }

    // `u` points away from the line.
    void cap(const Pt& p, const Pt& u) {
        if (_st.cap == LineCap::Butt) return;
        const Pt n{-u.second * _hw, u.first * _hw};
        if (_st.cap == LineCap::Round) { fan(p, {-n.first, -n.second}, kPi); return; }
        const Pt f{u.first * _hw, u.second * _hw};
        put({{p.first + n.first, p.second + n.second}, {p.first + n.first + f.first, p.second + n.second + f.second},
             {p.first - n.first + f.first, p.second - n.second + f.second}, {p.first - n.first, p.second - n.second}});
    }

    void join(const Pt& p, const Pt& u0, const Pt& u1) {
        const double dot = u0.first * u1.first + u0.second * u1.second;
        const double turn = std::atan2(u0.first * u1.second - u0.second * u1.first, dot);
        const double s = turn >= 0.0 ? -_hw : _hw; // the outer side
        const Pt a{-u0.second * s, u0.first * s}, b{-u1.second * s, u1.first * s};
        if (_st.join == LineJoin::Round) { fan(p, a, turn); return; }
        std::vector<Pt> poly{p, {p.first + a.first, p.second + a.second}};
        const double cos_half = std::cos(turn * 0.5);
        if (_st.join == LineJoin::Miter && cos_half * _st.miter_limit >= 1.0)
            poly.emplace_back(p.first + (a.first + b.first) / (1.0 + dot), p.second + (a.second + b.second) / (1.0 + dot));
        poly.emplace_back(p.first + b.first, p.second + b.second);
        put(poly);
    }

    // All polygons get the same orientation, so overlaps never cancel each other.
    void put(const std::vector<Pt>& poly) {
        double area = 0.0;
        for (size_t i = 0; i < poly.size(); ++i) {
            const Pt& a = poly[i];
            const Pt& b = poly[(i + 1) % poly.size()];
            area += (a.first - poly[0].first) * (b.second - poly[0].second) - (b.first - poly[0].first) * (a.second - poly[0].second);
        }
        Subpath sp;
        sp.closed = true;
        sp.pts.reserve(poly.size());
        auto add = [&](const Pt& p) {
            sp.pts.emplace_back(finite_coord(_xf.a * p.first + _xf.c * p.second + _xf.e),
                                finite_coord(_xf.b * p.first + _xf.d * p.second + _xf.f));
        };
        if (area < 0.0) for (auto it = poly.rbegin(); it != poly.rend(); ++it) add(*it);
        else for (const Pt& p : poly) add(p);
        _out.push_back(std::move(sp));
    }

    const StrokeStyle& _st;
    const Affine& _xf;
    std::vector<Subpath>& _out;
    double _hw, _tol;
    float _r_px;
};

} // namespace

int arc_segments(float r_px, float sweep) {
    if (!std::isfinite(r_px) || !std::isfinite(sweep)) return 1;
    const float step = 2.0f * std::acos(std::clamp(1.0f - 0.1f / std::max(r_px, 0.2f), 0.0f, 1.0f));
    return std::clamp(static_cast<int>(std::ceil(std::fabs(sweep) / std::max(step, 1e-3f))), 1, 4096);
}

void flatten_cubic(float x0, float y0, float x1, float y1, float x2, float y2, float x3, float y3,
                   float tol_sq, std::vector<std::pair<float, float>>& out, int depth) {
    float dx = x3 - x0, dy = y3 - y0;
    float d2 = std::fabs((x1 - x3) * dy - (y1 - y3) * dx);
    float d3 = std::fabs((x2 - x3) * dy - (y2 - y3) * dx);
    // The distance to the chord says nothing about a curve that returns to its start.
    const float chord = dx * dx + dy * dy;
    const float far = std::max((x1 - x0) * (x1 - x0) + (y1 - y0) * (y1 - y0), (x2 - x3) * (x2 - x3) + (y2 - y3) * (y2 - y3));
    if (depth >= 10 || ((d2 + d3) * (d2 + d3) <= tol_sq * chord && far <= 4.0f * chord) || far + chord <= tol_sq) {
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
                  float tol_sq, std::vector<std::pair<float, float>>& out, int depth) {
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
    float phi = rot_deg * kPi / 180.0f;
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
    if (!sweep && dtheta > 0.0f) dtheta -= 2.0f * kPi;
    else if (sweep && dtheta < 0.0f) dtheta += 2.0f * kPi;

    const int segs = arc_segments(std::max(rx, ry) * std::max(scale, 0.25f), dtheta);
    for (int i = 1; i <= segs; ++i) {
        float t = theta1 + dtheta * (static_cast<float>(i) / segs);
        float px = rx * std::cos(t), py = ry * std::sin(t);
        out.emplace_back(cp * px - sp * py + cx, sp * px + cp * py + cy);
    }
}

std::string absolute_path_text(std::string_view d) {
    std::string out;
    size_t i = 0;
    const auto skip = [&](bool comma) {
        for (bool seen = !comma; i < d.size() && (is_ascii_space(d[i]) || (d[i] == ',' && !seen)); ++i) seen |= d[i] == ',';
    };
    const auto read = [&](bool flag, float& v) {
        const size_t start = i;
        if (flag) {
            if (i >= d.size() || (d[i] != '0' && d[i] != '1')) return false;
            v = d[i++] == '1' ? 1.0f : 0.0f;
            return true;
        }
        if (i < d.size() && (d[i] == '+' || d[i] == '-')) ++i;
        bool dot = false, digit = false;
        for (; i < d.size() && (is_ascii_digit(d[i]) || (d[i] == '.' && !dot)); ++i) (d[i] == '.' ? dot : digit) = true;
        if (!digit) return false;
        if (size_t e = i + 1; e < d.size() && (d[i] == 'e' || d[i] == 'E')) {
            if (d[e] == '+' || d[e] == '-') ++e;
            if (e < d.size() && is_ascii_digit(d[e]))
                for (i = e; i < d.size() && is_ascii_digit(d[i]);) ++i;
        }
        v = std::strtof(std::string(d.substr(start, i - start)).c_str(), nullptr);
        return std::isfinite(v);
    };
    float cx = 0.0f, cy = 0.0f, sx = 0.0f, sy = 0.0f;
    char cmd = 0;
    for (skip(false); i < d.size(); skip(false)) {
        const bool named = is_ascii_alpha(d[i]);
        if (named) cmd = d[i++];
        const bool rel = cmd >= 'a';
        const char up = rel ? static_cast<char>(cmd - ('a' - 'A')) : cmd;
        if (!named && (!cmd || up == 'Z')) return {};
        if (out.empty() && up != 'M') return {};
        const std::string_view counts = "M2L2H1V1C6S4Q4T2A7Z0";
        const size_t at = counts.find(up);
        if (at == std::string_view::npos) return {};
        const int n = counts[at + 1] - '0';
        if (!out.empty()) out += ' ';
        out += up;
        float x = cx, y = cy;
        for (int k = 0; k < n; ++k) {
            float v = 0.0f;
            skip(k > 0);
            if (!read(up == 'A' && (k == 3 || k == 4), v)) return {};
            const bool is_x = up == 'H' || (up == 'A' ? k == 5 : up != 'V' && k % 2 == 0), is_y = up == 'V' || (up == 'A' ? k == 6 : up != 'H' && k % 2 == 1);
            if (rel) v += is_x ? cx : is_y ? cy : 0.0f;
            if (is_x) x = v;
            if (is_y) y = v;
            char buf[32];
            std::snprintf(buf, sizeof buf, " %.6g", static_cast<double>(v));
            out += buf;
        }
        if (up == 'Z') x = sx, y = sy;
        cx = x, cy = y;
        if (up == 'M') sx = x, sy = y, cmd = rel ? 'l' : 'L';
        const size_t here = i;
        skip(true);
        if (i >= d.size() && d.substr(here).find(',') != std::string_view::npos) return {};
    }
    return out;
}

void parse_path_d(std::string_view d, float scale, std::vector<Subpath>& polys, std::vector<std::vector<size_t>>* ends) {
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
    std::vector<size_t> cur_ends;
    auto flush = [&](bool is_closed) {
        if (cur.pts.size() >= 2) {
            cur.closed = is_closed;
            polys.push_back(std::move(cur));
            if (ends) ends->push_back(cur_ends);
        }
        cur_ends.clear();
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
        if (ends) {
            if (cur_ends.empty() && cur.pts.size() > 1) cur_ends.push_back(0);
            cur_ends.push_back(cur.pts.size() - 1);
        }
    }
    flush(false);
}

PixelRect path_bounds(const std::vector<Subpath>& polys) {
    float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
    for (const auto& sp : polys) {
        for (const auto& p : sp.pts) {
            const float x = finite_coord(p.first), y = finite_coord(p.second);
            x0 = std::min(x0, x); y0 = std::min(y0, y);
            x1 = std::max(x1, x); y1 = std::max(y1, y);
        }
    }
    if (x1 < x0) return {};
    return {static_cast<int>(std::floor(x0)), static_cast<int>(std::floor(y0)),
            static_cast<int>(std::ceil(x1)), static_cast<int>(std::ceil(y1))};
}

std::vector<Subpath> stroke_outline(const std::vector<Subpath>& polys, const StrokeStyle& style,
                                    const Affine& to_px, const PixelRect& visible) {
    std::vector<Subpath> out;
    Affine inv;
    if (!(style.width > 0.0f) || !std::isfinite(style.width) || visible.empty() || !to_px.invert(inv)) return out;
    Stroker stroker(style, to_px, out);
    if (style.dash.empty()) {
        for (const auto& sp : polys) stroker.line(sp);
        return out;
    }
    // Visible area in path coordinates, grown by the width of the pen and its square caps.
    Pt lo{1e30, 1e30}, hi{-1e30, -1e30};
    for (int k = 0; k < 4; ++k) {
        const auto p = inv.apply(static_cast<float>(k & 1 ? visible.x1 : visible.x0), static_cast<float>(k & 2 ? visible.y1 : visible.y0));
        lo = {std::min<double>(lo.first, p.first), std::min<double>(lo.second, p.second)};
        hi = {std::max<double>(hi.first, p.first), std::max<double>(hi.second, p.second)};
    }
    const double grow = style.width * std::max(1.0f, style.miter_limit);
    lo = {lo.first - grow, lo.second - grow};
    hi = {hi.first + grow, hi.second + grow};
    for (const auto& sp : dash_polylines(polys, style, lo, hi)) stroker.line(sp);
    return out;
}

namespace {

// Edge from top to bottom in clip coordinates; `dir` is the winding it adds to its right.
struct Edge {
    double y0, y1, x0, dx_dy;
    float dir;
};

// Adds the area right of a line from (xa, 0) to (xb, 1) times `h` as differences between pixels.
void add_cells(float* acc, float xa, float xb, float h) {
    const float x0 = std::min(xa, xb), x1 = std::max(xa, xb);
    const int i0 = static_cast<int>(x0), i1 = static_cast<int>(std::ceil(x1));
    if (i1 <= i0 + 1) {
        const float m = (x0 + x1) * 0.5f - static_cast<float>(i0);
        acc[i0] += h * (1.0f - m);
        acc[i0 + 1] += h * m;
        return;
    }
    const float s = 1.0f / (x1 - x0);
    const float f0 = 1.0f - (x0 - static_cast<float>(i0)), f1 = x1 - static_cast<float>(i1 - 1);
    const float first = 0.5f * s * f0 * f0, last = 0.5f * s * f1 * f1;
    acc[i0] += h * first;
    if (i1 == i0 + 2) {
        acc[i0 + 1] += h * (1.0f - first - last);
    } else {
        const float second = s * (f0 + 0.5f);
        acc[i0 + 1] += h * (second - first);
        for (int i = i0 + 2; i < i1 - 1; ++i) acc[i] += h * s;
        acc[i1 - 1] += h * (1.0f - (second + static_cast<float>(i1 - i0 - 3) * s) - last);
    }
    acc[i1] += h * last;
}

} // namespace

void fill_path(const std::vector<Subpath>& polys, bool evenodd, const PixelRect& clip, const CoverageRow& row) {
    if (clip.empty()) return;
    const int w = clip.x1 - clip.x0, h = clip.y1 - clip.y0;
    const double fw = w;
    std::vector<Edge> edges;
    for (const auto& sp : polys) {
        const size_t n = sp.pts.size();
        if (n < 3) continue;
        for (size_t i = 0; i < n; ++i) {
            const auto& p = sp.pts[i];
            const auto& q = sp.pts[i + 1 < n ? i + 1 : 0];
            double x0 = finite_coord(p.first) - static_cast<double>(clip.x0), y0 = finite_coord(p.second) - static_cast<double>(clip.y0);
            double x1 = finite_coord(q.first) - static_cast<double>(clip.x0), y1 = finite_coord(q.second) - static_cast<double>(clip.y0);
            if (y0 == y1 || std::max(y0, y1) <= 0.0 || std::min(y0, y1) >= h || std::min(x0, x1) >= fw) continue;
            const float dir = y0 < y1 ? 1.0f : -1.0f;
            if (y0 > y1) { std::swap(x0, x1); std::swap(y0, y1); }
            const double k = (x1 - x0) / (y1 - y0);
            if (y0 < 0.0) { x0 -= y0 * k; y0 = 0.0; }
            edges.push_back({y0, std::min<double>(y1, h), x0, k, dir});
        }
    }
    if (edges.empty()) return;

    // Edges ordered by their first row.
    int first = h;
    std::vector<uint32_t> start(static_cast<size_t>(h) + 1u, 0);
    for (const Edge& e : edges) {
        const int y = std::min(static_cast<int>(e.y0), h - 1);
        ++start[static_cast<size_t>(y) + 1u];
        first = std::min(first, y);
    }
    for (size_t y = 1; y < start.size(); ++y) start[y] += start[y - 1];
    std::vector<Edge> sorted(edges.size());
    {
        std::vector<uint32_t> at(start.begin(), start.end() - 1);
        for (const Edge& e : edges) sorted[at[static_cast<size_t>(std::min(static_cast<int>(e.y0), h - 1))]++] = e;
    }

    std::vector<Edge> active;
    std::vector<float> acc(static_cast<size_t>(w) + 2u, 0.0f);
    std::vector<uint8_t> cov(static_cast<size_t>(w));
    size_t next = 0;
    for (int y = first; y < h; ++y) {
        while (next < start[static_cast<size_t>(y) + 1u]) active.push_back(sorted[next++]);
        if (active.empty()) {
            if (next == sorted.size()) break;
            continue;
        }
        float lo = static_cast<float>(w), hi = 0.0f;
        for (size_t i = 0; i < active.size();) {
            const Edge& e = active[i];
            const double top = std::max<double>(e.y0, y), bottom = std::min<double>(e.y1, y + 1.0);
            const double hgt = bottom - top;
            if (hgt > 0.0) {
                double xa = e.x0 + (top - e.y0) * e.dx_dy, xb = e.x0 + (bottom - e.y0) * e.dx_dy;
                // Parts left of the clip count fully from its first pixel on, parts right of it not at all.
                auto part = [&](double a, double b, double share) {
                    const float ca = static_cast<float>(std::clamp(a, 0.0, fw)), cb = static_cast<float>(std::clamp(b, 0.0, fw));
                    if (ca >= static_cast<float>(w) && cb >= static_cast<float>(w)) return;
                    add_cells(acc.data(), ca, cb, static_cast<float>(share * hgt) * e.dir);
                    lo = std::min(lo, std::min(ca, cb));
                    hi = std::max(hi, std::max(ca, cb));
                };
                if (std::min(xa, xb) >= 0.0 && std::max(xa, xb) <= fw) {
                    part(xa, xb, 1.0);
                } else {
                    double cuts[4] = {0.0, 1.0, 1.0, 1.0};
                    int n = 1;
                    double t0 = (0.0 - xa) / (xb - xa), t1 = (fw - xa) / (xb - xa);
                    if (t0 > t1) std::swap(t0, t1);
                    if (t0 > 0.0 && t0 < 1.0) cuts[n++] = t0;
                    if (t1 > 0.0 && t1 < 1.0) cuts[n++] = t1;
                    cuts[n] = 1.0;
                    for (int c = 0; c < n; ++c)
                        part(xa + (xb - xa) * cuts[c], xa + (xb - xa) * cuts[c + 1], cuts[c + 1] - cuts[c]);
                }
            }
            if (e.y1 <= y + 1.0) {
                active[i] = active.back();
                active.pop_back();
            } else {
                ++i;
            }
        }
        if (lo > hi) continue;
        const int x0 = std::min(static_cast<int>(lo), w - 1);
        int x1 = std::min(static_cast<int>(std::ceil(hi)) + 1, w);
        float sum = 0.0f;
        auto to_cov = [&](float s) {
            float v = std::fabs(s);
            if (evenodd) {
                v = std::fmod(v, 2.0f);
                if (v > 1.0f) v = 2.0f - v;
            }
            return static_cast<uint8_t>(std::min(v, 1.0f) * 255.0f + 0.5f);
        };
        for (int x = x0; x < x1; ++x) {
            sum += acc[static_cast<size_t>(x)];
            cov[static_cast<size_t>(x)] = to_cov(sum);
        }
        std::fill(acc.begin() + x0, acc.begin() + std::min(x1 + 1, w + 2), 0.0f);
        // Edges beyond the right side of the clip were left out, so the last value goes on up to there.
        if (x1 < w) {
            if (const uint8_t rest = to_cov(sum)) {
                std::fill(cov.begin() + x1, cov.end(), rest);
                x1 = w;
            }
        }
        row(clip.y0 + y, clip.x0 + x0, clip.x0 + x1, cov.data() + x0);
    }
}

bool point_in_path(const std::vector<Subpath>& polys, bool evenodd, float x, float y) {
    int winding = 0;
    for (const auto& sp : polys) {
        const size_t n = sp.pts.size();
        if (n < 2) continue;
        for (size_t i = 0; i < n; ++i) {
            const auto& p = sp.pts[i];
            const auto& q = sp.pts[(i + 1) % n];
            const double dx = static_cast<double>(q.first) - p.first, dy = static_cast<double>(q.second) - p.second;
            const double px = static_cast<double>(x) - p.first, py = static_cast<double>(y) - p.second;
            // Points on the outline count as inside.
            const double len2 = dx * dx + dy * dy, t = len2 > 0.0 ? std::clamp((px * dx + py * dy) / len2, 0.0, 1.0) : 0.0;
            if (std::hypot(px - t * dx, py - t * dy) < 1e-4) return true;
            if ((p.second <= y) == (q.second <= y)) continue;
            const double side = dx * py - px * dy;
            if (dy > 0.0 ? side > 0.0 : side < 0.0) winding += dy > 0.0 ? 1 : -1;
        }
    }
    return evenodd ? (winding & 1) != 0 : winding != 0;
}

PathTrack::PathTrack(const std::vector<Subpath>& polys) {
    double from = 0.0;
    for (const Subpath& p : polys) {
        if (p.pts.empty()) continue;
        if (&p == &polys.front()) _start = {p.pts[0].first, p.pts[0].second};
        for (size_t i = 0, n = p.pts.size(); i + (p.closed ? 0 : 1) < n; ++i) {
            const auto& [x, y] = p.pts[i];
            const auto& to = p.pts[(i + 1) % n];
            const double dx = static_cast<double>(to.first) - static_cast<double>(x), dy = static_cast<double>(to.second) - static_cast<double>(y), len = std::hypot(dx, dy);
            if (!(len > 0.0)) continue;
            _pieces.push_back({from, len, {x, y, static_cast<float>(dx / len), static_cast<float>(dy / len)}});
            from += len;
        }
    }
}

PathTrack::Place PathTrack::at(float distance) const {
    if (_pieces.empty()) return _start;
    const double want = static_cast<double>(distance);
    auto p = std::upper_bound(_pieces.begin(), _pieces.end(), want, [](double v, const Piece& o) { return v < o.from; });
    if (p != _pieces.begin()) --p;
    const float along = static_cast<float>(std::clamp(want - p->from, 0.0, p->len));
    Place out = p->start;
    out.x += out.cos * along;
    out.y += out.sin * along;
    return out;
}

} // namespace brwsr
