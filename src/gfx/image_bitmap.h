// What createImageBitmap() makes of a picture (HTML 8.11.2): decoded, cropped, scaled and flipped, on any thread
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "gfx/image.h"

#include <cstdint>
#include <memory>
#include <vector>

namespace brwsr {

struct BitmapWork {
    std::vector<uint8_t> file;           // is decoded first, if it is given
    std::shared_ptr<const Image> source; // otherwise; nothing may write to it meanwhile
    bool crop = false;
    int  x = 0, y = 0, crop_width = 0, crop_height = 0; // may reach beyond the picture, which is transparent there
    uint32_t width = 0, height = 0;      // 0 = by the other one and the proportions
    bool nearest = false, flip = false;
    std::shared_ptr<Image> out;

    bool run(); // false: no picture, or too large a one
};

} // namespace brwsr
