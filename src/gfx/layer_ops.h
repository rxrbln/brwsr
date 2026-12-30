// CSS filters and blend modes on premultiplied RGBA8 layers
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "css/filter_ops.h"
#include "css/style.h"

#include <cstdint>

namespace brwsr {

// Distance in px by which the filters can move or spread colour.
float filter_outset(const FilterList& filters);

// Number of filters that move or spread colour.
int filter_spreads(const FilterList& filters);

// Factor by which a layer whose shorter side has `side` pixels may shrink before a wide blur.
int filter_reduction(const FilterList& filters, float scale, int side);

// Applies the filters in order to a w x h premultiplied buffer; `scale` converts px to pixels.
void apply_filters(uint8_t* px, int w, int h, const FilterList& filters, float scale);

// Composites `n` premultiplied pixels, scaled by cov / 255, onto premultiplied or opaque ones.
// `cov` points to one coverage value per pixel.
void blend_row(uint8_t* dst, const uint8_t* src, const uint8_t* cov, int n, BlendMode mode);

} // namespace brwsr
