// Boxes in 3D space: their matrices and the order in which they are painted (CSS Transforms 2)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "layout/layout.h"

#include <vector>

namespace brwsr {

// Planes with a negative z-index lie between the background of a box and its content
enum class PlanePart : uint8_t { None, Whole, Background, Content };

struct Plane3d {
    const LayoutBox* box = nullptr;
    Mat4 m; // to the coordinates around the box that starts the 3D space
    PlanePart part = PlanePart::Whole;
};

// The transform of a box with the perspective of the one around it, without what layout did by moving it
Mat4 box_matrix(const LayoutBox& b);

// Whether it is a plane of its own in the 3D space of the box around it
bool is_plane(const LayoutBox& b);

// A stacking context that contains its positioned descendants, because of transforms
bool has_3d_context(const LayoutBox& b);

// `root`, which shares its 3D space, and the planes in it that face the viewer, the farthest first
std::vector<Plane3d> planes_of(const LayoutBox& root);

// From the coordinates of the layout to those of the page
Planar page_mapping(const LayoutBox& b);

} // namespace brwsr
