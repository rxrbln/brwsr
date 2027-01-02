// What createImageBitmap() makes of a picture
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/image_bitmap.h"

#include "gfx/image_sampler.h"

#include <algorithm>
#include <cstring>
#include <limits>

namespace brwsr {

namespace {

constexpr int64_t kMaxPixels = int64_t{1} << 28; // 1 GB

std::shared_ptr<Image> blank(int64_t w, int64_t h) {
    if (w <= 0 || h <= 0 || w > std::numeric_limits<int>::max() || h > std::numeric_limits<int>::max() || w > kMaxPixels / h) return nullptr;
    auto img = std::make_shared<Image>();
    img->width = static_cast<int>(w);
    img->height = static_cast<int>(h);
    img->rgba.assign(static_cast<size_t>(w) * static_cast<size_t>(h) * 4, 0);
    return img;
}

std::shared_ptr<Image> cropped(const Image& img, int64_t x, int64_t y, int64_t w, int64_t h) {
    if (w < 0) { x += w; w = -w; }
    if (h < 0) { y += h; h = -h; }
    auto out = blank(w, h);
    if (!out) return nullptr;
    const int64_t x0 = std::max<int64_t>(x, 0), x1 = std::min<int64_t>(x + w, img.width);
    const int64_t y0 = std::max<int64_t>(y, 0), y1 = std::min<int64_t>(y + h, img.height);
    const std::vector<uint8_t>& from = img.active_rgba();
    for (int64_t row = y0; x0 < x1 && row < y1; ++row)
        std::memcpy(&out->rgba[static_cast<size_t>(((row - y) * w + x0 - x) * 4)], &from[static_cast<size_t>((row * img.width + x0) * 4)], static_cast<size_t>(x1 - x0) * 4);
    return out;
}

std::shared_ptr<Image> scaled(const Image& img, int64_t w, int64_t h, bool nearest) {
    auto out = blank(w, h);
    if (!out) return nullptr;
    const double dx = double(img.width) / double(w), dy = double(img.height) / double(h);
    const size_t stride = static_cast<size_t>(w) * 4;
    if (nearest) {
        const std::vector<uint8_t>& from = img.active_rgba();
        for (int64_t row = 0; row < h; ++row) {
            const size_t line = static_cast<size_t>(std::min<int64_t>(static_cast<int64_t>((double(row) + 0.5) * dy), img.height - 1)) * static_cast<size_t>(img.width);
            uint8_t* to = &out->rgba[static_cast<size_t>(row) * stride];
            for (int64_t col = 0; col < w; ++col, to += 4)
                std::memcpy(to, &from[(line + static_cast<size_t>(std::min<int64_t>(static_cast<int64_t>((double(col) + 0.5) * dx), img.width - 1))) * 4], 4);
        }
        return out;
    }
    const ImageSampler sampler(img, std::max(dx, dy));
    if (!sampler.valid()) return nullptr;
    for (int64_t row = 0; row < h; ++row) {
        uint8_t* to = &out->rgba[static_cast<size_t>(row) * stride];
        if (sampler.row(0.5 * dx, (double(row) + 0.5) * dy, dx, 0, static_cast<int>(w), to)) continue;
        for (uint8_t* const end = to + stride; to < end; to += 4)
            if (const unsigned a = to[3]; a && a < 255)
                for (int c = 0; c < 3; ++c) to[c] = static_cast<uint8_t>(std::min(255u, (to[c] * 255u + a / 2) / a));
    }
    return out;
}

} // namespace

bool BitmapWork::run() {
    if (!file.empty()) {
        auto decoded = std::make_shared<Image>();
        if (!decode_image(file.data(), file.size(), *decoded)) return false;
        source = std::move(decoded);
    }
    if (!source || !source->valid()) return false;
    std::shared_ptr<Image> made = crop ? cropped(*source, x, y, crop_width, crop_height) : nullptr;
    if (crop && !made) return false;
    const Image& area = made ? *made : *source;
    const int64_t w = width ? width : height ? (int64_t{area.width} * height + area.height - 1) / area.height : area.width;
    const int64_t h = height ? height : width ? (int64_t{area.height} * width + area.width - 1) / area.width : area.height;
    if (w != area.width || h != area.height) made = scaled(area, w, h, nearest);
    else if (!made) made = cropped(*source, 0, 0, w, h);
    if (!made) return false;
    const size_t stride = static_cast<size_t>(made->width) * 4;
    if (flip)
        for (size_t top = 0, bottom = static_cast<size_t>(made->height) - 1; top < bottom; ++top, --bottom)
            std::swap_ranges(&made->rgba[top * stride], &made->rgba[top * stride] + stride, &made->rgba[bottom * stride]);
    made->origin_clean = source->origin_clean;
    out = std::move(made);
    source.reset();
    return true;
}

} // namespace brwsr
