// 4x4 matrices of CSS Transforms 2, and what they do to a plane
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include <utility>
#include <vector>

namespace brwsr {

struct Rect;

// For column vectors: m[row][column]
struct Mat4 {
    double m[4][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}, {0, 0, 0, 1}};

    static Mat4 translate(double x, double y, double z);
    static Mat4 scale(double x, double y, double z);
    static Mat4 rotate(double x, double y, double z, double angle); // around the axis, in radians
    static Mat4 perspective(double distance); // below 1px like 1px
    static Mat4 affine(const float v[6]);     // matrix(a, b, c, d, tx, ty)

    Mat4 operator*(const Mat4& b) const;
    bool operator==(const Mat4&) const = default;
    double determinant() const;
    bool invert(Mat4& out) const;
    Mat4 around(double x, double y, double z) const; // with this point as the origin
    Mat4 flattened() const;    // what is left of it for a parent without preserve-3d
    bool is_2d() const;
    bool shows_back() const;   // the plane z = 0 is seen from behind
};

// The way from `a` to `b` by their parts: scale, skew, turn, move and perspective (CSS Transforms 2, 12)
Mat4 mix_matrices(const Mat4& a, const Mat4& b, double t);

// A mapping of the plane: x' = (v0 x + v2 y + v4) / w, y' = (v1 x + v3 y + v5) / w, w = v6 x + v7 y + v8.
// The first six are those of matrix(), so an affine one can be read as these.
struct Planar {
    float v[9] = {1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f};

    Planar() = default;
    Planar(const float affine[6]);
    explicit Planar(const Mat4& m); // for z = 0

    bool operator==(const Planar&) const = default;
    bool affine() const { return v[6] == 0.0f && v[7] == 0.0f && v[8] == 1.0f; }
    bool finite() const;
    Planar operator*(const Planar& b) const;
    bool invert(Planar& out) const;
    bool map(float& x, float& y) const; // false behind the viewer
    // The part of `r` in front of the viewer, mapped. No points if there is none.
    std::vector<std::pair<float, float>> map_quad(const Rect& r) const;
    Rect bounds(const Rect& r) const;
    float stretch(const Rect& r) const; // largest scale in any direction on the visible part of `r`
};

} // namespace brwsr
