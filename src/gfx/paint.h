// LayoutBox tree to viewport-independent layered DisplayList painter
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "gfx/display_list.h"
#include "layout/layout.h"

namespace brwsr {

// Builds document-space scrollable commands (`out.cmds`) and viewport-space
// fixed overlays (`out.fixed_cmds`) once per layout/style change (independent of scroll).
void build_display_list(const LayoutBox* root, DisplayList& out);

} // namespace brwsr
