// Matrices of transform, translate, rotate, scale and perspective (CSS Transforms 1 and 2)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "css/style.h"

#include <cmath>

namespace brwsr {

bool ComputedStyle::shares_3d_space() const {
    return preserve_3d && !flat_group && overflow == Overflow::Visible && overflow_x == Overflow::Visible && overflow_y == Overflow::Visible &&
           opacity >= 1.0f && !filters && backdrop_blur <= 0.0f && clip_path.kind == ClipPath::Kind::None && !mask && mix_blend_mode == BlendMode::Normal;
}

Mat4 ComputedStyle::ops_matrix(const std::vector<TransformOp>& ops, float bw, float bh) const {
    using K = TransformOp::Kind;
    Mat4 t;
    for (const TransformOp& op : ops) {
        switch (op.kind) {
        case K::Translate:
            t = t * Mat4::translate(op.tx.resolve(bw, font_size, 16.0f, bw, bh), op.ty.resolve(bh, font_size, 16.0f, bw, bh), op.v[2]);
            break;
        case K::Scale: t = t * Mat4::scale(op.v[0], op.v[1], op.v[2]); break;
        case K::Rotate: t = t * Mat4::rotate(0.0, 0.0, 1.0, op.v[0]); break;
        case K::Rotate3d: t = t * Mat4::rotate(op.v[0], op.v[1], op.v[2], op.v[3]); break;
        case K::Skew: {
            const float m[6] = {1.0f, std::tan(op.v[1]), std::tan(op.v[0]), 1.0f, 0.0f, 0.0f};
            t = t * Mat4::affine(m);
            break;
        }
        case K::Matrix: t = t * Mat4::affine(op.v); break;
        case K::Matrix3d: if (op.m4) t = t * *op.m4; break;
        case K::Perspective: if (std::isfinite(op.v[0])) t = t * Mat4::perspective(op.v[0]); break;
        }
    }
    return t;
}

Mat4 ComputedStyle::transform_matrix(float bx, float by, float bw, float bh) const {
    if (!has_any_transform()) return {};
    Mat4 t;
    for (const auto* ops : {&own_translate, &own_rotate, &own_scale, &transforms}) if (!ops->empty()) t = t * ops_matrix(*ops, bw, bh);
    return t.around(bx + transform_origin_x.resolve(bw, font_size, 16.0f, bw, bh), by + transform_origin_y.resolve(bh, font_size, 16.0f, bw, bh),
                    transform_origin_z);
}

Mat4 ComputedStyle::perspective_matrix(float bx, float by, float bw, float bh) const {
    if (perspective < 0.0f) return {};
    return Mat4::perspective(perspective).around(bx + perspective_origin_x.resolve(bw, font_size, 16.0f, bw, bh),
                                                 by + perspective_origin_y.resolve(bh, font_size, 16.0f, bw, bh), 0.0);
}

bool ComputedStyle::is_pure_translation(const Mat4& m) {
    for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) {
        if (c == 3 && r < 2) continue;
        if (std::fabs(m.m[r][c] - (r == c ? 1.0 : 0.0)) > (r == 3 ? 1e-7 : 1e-4)) return false;
    }
    return true;
}

} // namespace brwsr
