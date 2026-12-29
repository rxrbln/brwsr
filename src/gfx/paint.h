// LayoutBox tree to DisplayList painter
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "gfx/display_list.h"
#include "layout/layout.h"

namespace brwsr {

void build_display_list(const LayoutBox* root, DisplayList& out, float scroll_y, float chrome_y);

} // namespace brwsr
