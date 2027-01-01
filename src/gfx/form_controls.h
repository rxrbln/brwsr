// The parts of form controls that the system draws: check boxes, radio buttons, sliders, gauges and menu arrows
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "layout/layout.h"

#include <vector>

namespace brwsr {

// Whether the control is drawn in place of the background and the borders that the page gives it
bool replaces_frame(const LayoutBox& box);
void paint_form_control(const LayoutBox& box, std::vector<DrawCmd>& out, float op);

// A color property with `auto`, in which case or without a value it is `other`
Color color_or(const ComputedStyle& st, std::string_view prop, Color other);

} // namespace brwsr
