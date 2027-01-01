// 4x4 matrices of CSS Transforms 2, and what they do to a plane
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/matrix.h"
#include "gfx/display_index.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <tuple>

namespace brwsr {

namespace {

constexpr double kNearest = 1e-3; // smallest w that is drawn: 1000 times as large

double det3(double a, double b, double c, double d, double e, double f, double g, double h, double i) {
    return a * (e * i - f * h) - b * (d * i - f * g) + c * (d * h - e * g);
}

// Of `m` without one row and column
double minor_of(const Mat4& m, int row, int col) {
    double v[9];
    int n = 0;
    for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) if (r != row && c != col) v[n++] = m.m[r][c];
    return det3(v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8]);
}

// The corners of `r`, cut where w gets too small
std::vector<std::pair<double, double>> in_front(const float v[9], const Rect& r) {
    const std::pair<double, double> corner[4] = {{r.x, r.y}, {double{r.x} + r.w, r.y}, {double{r.x} + r.w, double{r.y} + r.h}, {r.x, double{r.y} + r.h}};
    auto w = [&](const std::pair<double, double>& p) { return p.first * v[6] + p.second * v[7] + v[8]; };
    std::vector<std::pair<double, double>> out;
    for (int i = 0; i < 4; ++i) {
        const auto &a = corner[i], &b = corner[(i + 1) % 4];
        const double wa = w(a), wb = w(b);
        if (wa >= kNearest) out.push_back(a);
        if ((wa >= kNearest) == (wb >= kNearest)) continue;
        const double t = (kNearest - wa) / (wb - wa);
        out.emplace_back(a.first + (b.first - a.first) * t, a.second + (b.second - a.second) * t);
    }
    return out;
}

using Vec3 = std::array<double, 3>;

double dot(const Vec3& a, const Vec3& b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
Vec3 add(const Vec3& a, const Vec3& b, double k) { return {a[0] + b[0] * k, a[1] + b[1] * k, a[2] + b[2] * k}; }

// The parts of a matrix that are mixed each on its own
struct Unmatrix {
    Vec3 move{}, scale{}, skew{}; // skew: xy, xz, yz
    std::array<double, 4> perspective{}, turn{}; // turn: a quaternion

    bool split(Mat4 m) {
        if (m.m[3][3] == 0.0) return false;
        const double w = m.m[3][3];
        for (auto& row : m.m) for (double& v : row) v /= w;
        Mat4 solid = m, back;
        for (int i = 0; i < 4; ++i) solid.m[3][i] = i == 3 ? 1.0 : 0.0;
        if (!solid.invert(back)) return false;
        for (size_t c = 0; c < 4; ++c) {
            perspective[c] = 0.0;
            for (size_t k = 0; k < 4; ++k) perspective[c] += m.m[3][k] * back.m[k][c];
        }
        Vec3 col[3];
        for (size_t c = 0; c < 3; ++c) {
            move[c] = m.m[c][3];
            for (size_t k = 0; k < 3; ++k) col[c][k] = m.m[k][c];
        }
        auto normalize = [](Vec3& v) {
            const double len = std::sqrt(dot(v, v));
            for (double& x : v) x /= len;
            return len;
        };
        scale[0] = normalize(col[0]);
        skew[0] = dot(col[0], col[1]);
        col[1] = add(col[1], col[0], -skew[0]);
        scale[1] = normalize(col[1]);
        skew[0] /= scale[1];
        skew[1] = dot(col[0], col[2]);
        col[2] = add(col[2], col[0], -skew[1]);
        skew[2] = dot(col[1], col[2]);
        col[2] = add(col[2], col[1], -skew[2]);
        scale[2] = normalize(col[2]);
        skew[1] /= scale[2];
        skew[2] /= scale[2];
        const Vec3 cross = {col[1][1] * col[2][2] - col[1][2] * col[2][1], col[1][2] * col[2][0] - col[1][0] * col[2][2], col[1][0] * col[2][1] - col[1][1] * col[2][0]};
        if (dot(col[0], cross) < 0.0) for (size_t i = 0; i < 3; ++i) {
            scale[i] = -scale[i];
            for (double& v : col[i]) v = -v;
        }
        auto part = [](double v) { return 0.5 * std::sqrt(std::max(0.0, v)); };
        const double x = col[0][0], y = col[1][1], z = col[2][2];
        turn = {std::copysign(part(1.0 + x - y - z), col[1][2] - col[2][1]), std::copysign(part(1.0 - x + y - z), col[2][0] - col[0][2]),
                std::copysign(part(1.0 - x - y + z), col[0][1] - col[1][0]), part(1.0 + x + y + z)};
        // Half a turn has no w to take the signs from
        if (turn[3] < 1e-6) {
            turn = {part(1.0 + x - y - z), part(1.0 - x + y - z), part(1.0 - x - y + z), 0.0};
            if (turn[0] > 1e-6) {
                turn[1] = std::copysign(turn[1], col[0][1]);
                turn[2] = std::copysign(turn[2], col[0][2]);
            } else {
                turn[2] = std::copysign(turn[2], col[1][2]);
            }
        }
        return true;
    }
};

} // namespace

Mat4 mix_matrices(const Mat4& a, const Mat4& b, double t) {
    Unmatrix x, y;
    if (!x.split(a) || !y.split(b)) return t < 0.5 ? a : b;
    auto mix = [&](double p, double q) { return p + (q - p) * t; };
    Mat4 m;
    for (size_t i = 0; i < 4; ++i) m.m[3][i] = mix(x.perspective[i], y.perspective[i]);
    m = m * Mat4::translate(mix(x.move[0], y.move[0]), mix(x.move[1], y.move[1]), mix(x.move[2], y.move[2]));
    double way = 0.0, u = 1.0 - t, v = t;
    for (size_t i = 0; i < 4; ++i) way += x.turn[i] * y.turn[i];
    const double sign = way < 0.0 ? -1.0 : 1.0;
    way = std::min(1.0, std::fabs(way));
    if (way < 0.999999) {
        const double angle = std::acos(way), s = std::sin(angle);
        u = std::sin((1.0 - t) * angle) / s;
        v = std::sin(t * angle) / s;
    }
    double q[4];
    for (size_t i = 0; i < 4; ++i) q[i] = x.turn[i] * u + y.turn[i] * v * sign;
    const double len = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2]);
    if (len > 0.0) m = m * Mat4::rotate(q[0], q[1], q[2], 2.0 * std::atan2(len, q[3]));
    for (const auto& [row, col, at] : {std::tuple<int, int, size_t>{1, 2, 2}, {0, 2, 1}, {0, 1, 0}}) {
        Mat4 skew;
        skew.m[row][col] = mix(x.skew[at], y.skew[at]);
        m = m * skew;
    }
    return m * Mat4::scale(mix(x.scale[0], y.scale[0]), mix(x.scale[1], y.scale[1]), mix(x.scale[2], y.scale[2]));
}

Mat4 Mat4::translate(double x, double y, double z) {
    Mat4 r;
    r.m[0][3] = x;
    r.m[1][3] = y;
    r.m[2][3] = z;
    return r;
}

Mat4 Mat4::scale(double x, double y, double z) {
    Mat4 r;
    r.m[0][0] = x;
    r.m[1][1] = y;
    r.m[2][2] = z;
    return r;
}

Mat4 Mat4::rotate(double x, double y, double z, double angle) {
    Mat4 r;
    const double len = std::sqrt(x * x + y * y + z * z);
    if (!(len > 0.0)) return r;
    x /= len;
    y /= len;
    z /= len;
    const double c = std::cos(angle), s = std::sin(angle), t = 1.0 - c;
    const double v[3][3] = {{t * x * x + c, t * x * y - s * z, t * x * z + s * y},
                            {t * x * y + s * z, t * y * y + c, t * y * z - s * x},
                            {t * x * z - s * y, t * y * z + s * x, t * z * z + c}};
    for (int i = 0; i < 3; ++i) for (int k = 0; k < 3; ++k) r.m[i][k] = v[i][k];
    return r;
}

Mat4 Mat4::perspective(double distance) {
    Mat4 r;
    r.m[3][2] = -1.0 / std::max(1.0, distance);
    return r;
}

Mat4 Mat4::affine(const float v[6]) {
    Mat4 r;
    r.m[0][0] = v[0]; r.m[0][1] = v[2]; r.m[0][3] = v[4];
    r.m[1][0] = v[1]; r.m[1][1] = v[3]; r.m[1][3] = v[5];
    return r;
}

Mat4 Mat4::operator*(const Mat4& b) const {
    Mat4 r;
    for (int i = 0; i < 4; ++i) for (int k = 0; k < 4; ++k)
        r.m[i][k] = m[i][0] * b.m[0][k] + m[i][1] * b.m[1][k] + m[i][2] * b.m[2][k] + m[i][3] * b.m[3][k];
    return r;
}

double Mat4::determinant() const {
    double d = 0.0;
    for (int c = 0; c < 4; ++c) d += (c & 1 ? -1.0 : 1.0) * m[0][c] * minor_of(*this, 0, c);
    return d;
}

bool Mat4::invert(Mat4& out) const {
    const double d = determinant();
    if (!std::isfinite(d) || std::fabs(d) < 1e-15) return false;
    Mat4 r;
    for (int i = 0; i < 4; ++i) for (int k = 0; k < 4; ++k) r.m[k][i] = ((i + k) & 1 ? -1.0 : 1.0) * minor_of(*this, i, k) / d;
    out = r;
    return true;
}

Mat4 Mat4::around(double x, double y, double z) const { return translate(x, y, z) * *this * translate(-x, -y, -z); }

Mat4 Mat4::flattened() const {
    Mat4 r = *this;
    for (int i = 0; i < 4; ++i) r.m[2][i] = r.m[i][2] = i == 2 ? 1.0 : 0.0;
    return r;
}

bool Mat4::is_2d() const {
    for (int i = 0; i < 4; ++i) {
        const double want = i == 2 ? 1.0 : 0.0;
        if (m[2][i] != want || m[i][2] != want) return false;
    }
    return m[3][0] == 0.0 && m[3][1] == 0.0 && m[3][3] == 1.0;
}

bool Mat4::shows_back() const {
    // The z of the normal, which the inverse maps
    return determinant() * minor_of(*this, 2, 2) < 0.0;
}

Planar::Planar(const float affine[6]) { std::copy(affine, affine + 6, v); }

Planar::Planar(const Mat4& m) {
    const double w = m.m[3][0] == 0.0 && m.m[3][1] == 0.0 && m.m[3][3] > 0.0 ? m.m[3][3] : 1.0;
    const double to[9] = {m.m[0][0], m.m[1][0], m.m[0][1], m.m[1][1], m.m[0][3], m.m[1][3], m.m[3][0], m.m[3][1], m.m[3][3]};
    for (int i = 0; i < 9; ++i) v[i] = static_cast<float>(to[i] / w);
}

bool Planar::finite() const {
    return std::all_of(v, v + 9, [](float f) { return std::isfinite(f); });
}

Planar Planar::operator*(const Planar& b) const {
    // By rows: x, y, w
    const int at[3][3] = {{0, 2, 4}, {1, 3, 5}, {6, 7, 8}};
    Planar r;
    for (const auto& row : at) for (int c = 0; c < 3; ++c) {
        double sum = 0.0;
        for (int k = 0; k < 3; ++k) sum += static_cast<double>(v[row[k]]) * b.v[at[k][c]];
        r.v[row[c]] = static_cast<float>(sum);
    }
    return r;
}

bool Planar::invert(Planar& out) const {
    const double a = v[0], b = v[1], c = v[2], d = v[3], x = v[4], y = v[5], g = v[6], h = v[7], w = v[8];
    const double det = det3(a, c, x, b, d, y, g, h, w);
    if (!std::isfinite(det) || std::fabs(det) < 1e-9) return false;
    const double to[9] = {d * w - y * h, y * g - b * w, x * h - c * w, a * w - x * g, c * y - x * d, x * b - a * y, b * h - d * g, c * g - a * h, a * d - c * b};
    const bool flat = affine();
    for (int i = 0; i < 9; ++i) out.v[i] = static_cast<float>(to[i] / det);
    if (flat) {
        out.v[6] = out.v[7] = 0.0f;
        out.v[8] = 1.0f;
    }
    return true;
}

bool Planar::map(float& x, float& y) const {
    const double w = static_cast<double>(v[6]) * x + static_cast<double>(v[7]) * y + v[8];
    if (!(w > 0.0)) return false;
    const double nx = (static_cast<double>(v[0]) * x + static_cast<double>(v[2]) * y + v[4]) / w;
    const double ny = (static_cast<double>(v[1]) * x + static_cast<double>(v[3]) * y + v[5]) / w;
    x = static_cast<float>(nx);
    y = static_cast<float>(ny);
    return true;
}

std::vector<std::pair<float, float>> Planar::map_quad(const Rect& r) const {
    std::vector<std::pair<float, float>> out;
    for (const auto& [x, y] : in_front(v, r)) {
        const double w = x * v[6] + y * v[7] + v[8];
        out.emplace_back(static_cast<float>((x * v[0] + y * v[2] + v[4]) / w), static_cast<float>((x * v[1] + y * v[3] + v[5]) / w));
    }
    return out;
}

Rect Planar::bounds(const Rect& r) const {
    if (affine()) return rect_transform(v, r);
    const auto quad = map_quad(r);
    if (quad.empty()) return {};
    float x0 = quad[0].first, y0 = quad[0].second, x1 = x0, y1 = y0;
    for (const auto& [x, y] : quad) {
        x0 = std::min(x0, x);
        y0 = std::min(y0, y);
        x1 = std::max(x1, x);
        y1 = std::max(y1, y);
    }
    return {x0, y0, x1 - x0, y1 - y0};
}

float Planar::stretch(const Rect& r) const {
    if (affine()) return std::max(std::hypot(v[0], v[1]), std::hypot(v[2], v[3]));
    double most = 0.0;
    for (const auto& [x, y] : in_front(v, r)) {
        const double w = x * v[6] + y * v[7] + v[8];
        const double px = (x * v[0] + y * v[2] + v[4]) / w, py = (x * v[1] + y * v[3] + v[5]) / w;
        most = std::max({most, std::hypot(v[0] - px * v[6], v[1] - py * v[6]) / w, std::hypot(v[2] - px * v[7], v[3] - py * v[7]) / w});
    }
    return static_cast<float>(most);
}

} // namespace brwsr
