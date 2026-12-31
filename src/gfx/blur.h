// Gaussian blur of RGBA8 and coverage buffers, used by filters, backdrops and canvas shadows
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstdint>

namespace brwsr {

// Distance in pixels over which a blur of `sigma` spreads colour.
int blur_margin(float sigma);

// Blurs `channels` interleaved channels in place. Pixels outside count as zero, or as the
// nearest edge pixel with `extend_edges`. RGBA has to be premultiplied.
void gaussian_blur(uint8_t* px, int w, int h, int channels, float sigma_x, float sigma_y,
                   bool extend_edges = false);
void gaussian_blur(float* px, int w, int h, int channels, float sigma_x, float sigma_y,
                   bool extend_edges = false);

} // namespace brwsr
