// SPDX-License-Identifier: GPL-2.0-only
#pragma once

namespace brwsr {

// SDL window coordinates, in the same units as the desktop viewport.
// The UI thread publishes a snapshot so script threads never call SDL.
struct DisplayGeometry {
    int width = 0, height = 0;
    int avail_width = 0, avail_height = 0, avail_left = 0, avail_top = 0;
    int outer_width = 0, outer_height = 0, x = 0, y = 0;
};

#ifdef BRWSR_KRNL
inline DisplayGeometry display_geometry() { return {}; }
#else
DisplayGeometry display_geometry();
#endif

} // namespace brwsr
