// rivr SSA/SIMD JIT-compiled media DSP kernels registered into krnl/lib/media::dsp_ops()
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

namespace brwsr {

// Compiles hot video/audio DSP kernels (YUV420p->RGBA8, 4x4 IDCT, bilinear MC, MDCT overlap-add)
// via rivr's native SSA optimizing & auto-vectorizing JIT and installs them into media::set_dsp_ops().
// Safe to call repeatedly; falls back cleanly to scalar C++20 kernels when rivr JIT is disabled.
bool init_rivr_media_jit();
bool rivr_media_jit_active();

} // namespace brwsr
