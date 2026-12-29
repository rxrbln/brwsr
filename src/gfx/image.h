// Image codec facade backed by krnl shared PNG, JPEG, JPEG XL, BMP, and PPM decoders
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace brwsr {

struct Image {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> rgba; // width * height * 4 straight RGBA8 (byte-order)
    uint32_t gl_tex_id = 0;    // lazily uploaded GPU texture handle

    bool valid() const { return width > 0 && height > 0 && rgba.size() == static_cast<size_t>(width) * height * 4; }
};

bool decode_png(const uint8_t* data, size_t len, Image& out);
bool decode_jpeg(const uint8_t* data, size_t len, Image& out);
bool decode_jxl(const uint8_t* data, size_t len, Image& out);
bool decode_gif(const uint8_t* data, size_t len, Image& out);
bool decode_webp(const uint8_t* data, size_t len, Image& out);
bool decode_bmp(const uint8_t* data, size_t len, Image& out);
bool decode_ppm(const uint8_t* data, size_t len, Image& out);
bool decode_image(const uint8_t* data, size_t len, Image& out);

bool write_png(const std::string& path, int w, int h, const uint8_t* rgba);
bool write_ppm(const std::string& path, int w, int h, const uint8_t* rgba);
bool write_bmp(const std::string& path, int w, int h, const uint8_t* rgba);

using ImageCache = std::unordered_map<std::string, std::shared_ptr<Image>>;

} // namespace brwsr
