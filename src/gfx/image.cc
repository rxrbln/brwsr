// Image codec facade delegating raster image decoding to krnl/lib/media/image.h
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/image.h"
#include "gfx/svg.h"

#include "abi/endian.h"
#include "media/image.h"

#include <cstdio>
#include <cstring>

namespace brwsr {

namespace {

bool from_media_frame(media::ImageFrame&& src, Image& out) {
    if (!src.valid() || src.format != media::PixelFormat::Rgba8) return false;
    out.width = static_cast<int>(src.width);
    out.height = static_cast<int>(src.height);
    out.rgba = std::move(src.pixels);
    out.gl_tex_id = 0;
    return true;
}

bool from_usr_rgba(usr::ImageRgba&& src, Image& out) {
    if (!src.valid()) return false;
    out.width = src.width;
    out.height = src.height;
    out.rgba = std::move(src.rgba);
    out.gl_tex_id = 0;
    return true;
}

} // namespace

bool decode_png(const uint8_t* data, size_t len, Image& out) {
    usr::ImageRgba tmp;
    return usr::decode_png(data, len, tmp) && from_usr_rgba(std::move(tmp), out);
}

bool decode_jpeg(const uint8_t* data, size_t len, Image& out) {
    usr::ImageRgba tmp;
    return usr::decode_jpeg(data, len, tmp) && from_usr_rgba(std::move(tmp), out);
}

bool decode_jxl(const uint8_t* data, size_t len, Image& out) {
    usr::ImageRgba tmp;
    return usr::decode_jxl(data, len, tmp) && from_usr_rgba(std::move(tmp), out);
}

bool decode_gif(const uint8_t* data, size_t len, Image& out) {
    usr::ImageRgba tmp;
    return usr::decode_gif(data, len, tmp) && from_usr_rgba(std::move(tmp), out);
}

bool decode_webp(const uint8_t* data, size_t len, Image& out) {
    usr::ImageRgba tmp;
    return usr::decode_webp(data, len, tmp) && from_usr_rgba(std::move(tmp), out);
}

bool decode_bmp(const uint8_t* data, size_t len, Image& out) {
    media::ImageFrame tmp;
    return media::decode_bmp(data, len, tmp) && from_media_frame(std::move(tmp), out);
}

bool decode_ppm(const uint8_t* data, size_t len, Image& out) {
    media::ImageFrame tmp;
    return media::decode_pnm(data, len, tmp) && from_media_frame(std::move(tmp), out);
}

bool decode_image(const uint8_t* data, size_t len, Image& out) {
    if (!data || len < 4) return false;
    media::ImageFrame frame;
    if (media::decode_image(data, len, frame)) {
        return from_media_frame(std::move(frame), out);
    }
    // Standalone SVG text (e.g. image/svg+xml)
    std::string_view sv(reinterpret_cast<const char*>(data), len);
    if (sv.find("<svg") != std::string_view::npos || sv.find("<SVG") != std::string_view::npos)
        return decode_svg(sv, 0, 0, Color::rgb(17, 24, 39), out);
    return false;
}

bool write_png(const std::string& path, int w, int h, const uint8_t* rgba) {
    std::vector<uint8_t> png;
    if (!usr::encode_png_rgba(w, h, rgba, png)) return false;
    FILE* fp = std::fopen(path.c_str(), "wb");
    if (!fp) return false;
    bool ok = std::fwrite(png.data(), 1, png.size(), fp) == png.size();
    std::fclose(fp);
    return ok;
}

bool write_ppm(const std::string& path, int w, int h, const uint8_t* rgba) {
    FILE* fp = std::fopen(path.c_str(), "wb");
    if (!fp) return false;
    std::fprintf(fp, "P6\n%d %d\n255\n", w, h);
    std::vector<uint8_t> row(static_cast<size_t>(w) * 3);
    for (int y = 0; y < h; ++y) {
        const uint8_t* s = rgba + static_cast<size_t>(y) * w * 4;
        for (int x = 0; x < w; ++x) {
            row[x * 3 + 0] = s[x * 4 + 0];
            row[x * 3 + 1] = s[x * 4 + 1];
            row[x * 3 + 2] = s[x * 4 + 2];
        }
        std::fwrite(row.data(), 1, row.size(), fp);
    }
    std::fclose(fp);
    return true;
}

bool write_bmp(const std::string& path, int w, int h, const uint8_t* rgba) {
    FILE* fp = std::fopen(path.c_str(), "wb");
    if (!fp) return false;
    const uint32_t row_bytes = (static_cast<uint32_t>(w) * 3 + 3) & ~3u;
    const uint32_t img_bytes = row_bytes * static_cast<uint32_t>(h);
    uint8_t hdr[54]{};
    hdr[0] = 'B'; hdr[1] = 'M';
    abi::wr_le32(hdr + 2, 54 + img_bytes);
    abi::wr_le32(hdr + 10, 54);
    abi::wr_le32(hdr + 14, 40);
    abi::wr_le32(hdr + 18, static_cast<uint32_t>(w));
    abi::wr_le32(hdr + 22, static_cast<uint32_t>(h));
    abi::wr_le16(hdr + 26, 1);
    abi::wr_le16(hdr + 28, 24);
    abi::wr_le32(hdr + 34, img_bytes);
    std::fwrite(hdr, 1, 54, fp);

    std::vector<uint8_t> row(row_bytes, 0);
    for (int y = h - 1; y >= 0; --y) {
        const uint8_t* s = rgba + static_cast<size_t>(y) * w * 4;
        for (int x = 0; x < w; ++x) {
            row[x * 3 + 0] = s[x * 4 + 2];
            row[x * 3 + 1] = s[x * 4 + 1];
            row[x * 3 + 2] = s[x * 4 + 0];
        }
        std::fwrite(row.data(), 1, row_bytes, fp);
    }
    std::fclose(fp);
    return true;
}

} // namespace brwsr
