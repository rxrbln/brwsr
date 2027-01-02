// CSS filters and blend modes on premultiplied RGBA8 layers
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "css/filter_ops.h"
#include "css/style.h"
#include "gfx/display_list.h"
#include "gfx/gpu.h"
#include "gfx/path_raster.h"

#include <cstdint>
#include <vector>

namespace brwsr {

// Whether it refers to a <filter>, which runs on the CPU.
bool has_svg_filter(const FilterList& filters);

// Distance in px by which the filters can move or spread colour.
float filter_outset(const FilterList& filters);

// Number of filters that move or spread colour.
int filter_spreads(const FilterList& filters);

// Factor by which a layer may shrink before a wide blur.
int filter_reduction(const FilterList& filters, float scale);

// Applies the filters in order to a w x h premultiplied buffer; `scale` converts px to pixels.
// With `repeat_edge` blurs go on beyond the buffer with its edge pixels. A <filter> needs the whole `to_px`, and the border box.
void apply_filters(uint8_t* px, int w, int h, const FilterList& filters, float scale, bool repeat_edge = false);
void apply_filters(uint8_t* px, int w, int h, const FilterList& filters, const Affine& to_px, bool repeat_edge = false, const Rect& box = {}); // from the units of the filters to pixels

// Appends the same as effects for the GPU.
void filter_chain(const FilterList& filters, float scale, bool repeat_edge, std::vector<gfx::Effect>& out);

// Standard deviation in px of all blurs together.
float total_blur(const FilterList& filters);

// Composites `n` premultiplied pixels, scaled by cov / 255, onto premultiplied or opaque ones.
// `cov` points to one coverage value per pixel.
gfx::Blend blend_of(BlendMode mode); // not for Normal and PlusLighter
void blend_row(uint8_t* dst, const uint8_t* src, const uint8_t* cov, int n, BlendMode mode);

} // namespace brwsr
