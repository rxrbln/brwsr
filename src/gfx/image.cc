// Image codec facade delegating PNG, JPEG, and JPEG XL to krnl/user/common/
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/image.h"
#include "gfx/svg.h"

#include "abi/endian.h"
#include "common/image_gif.h"
#include "common/image_jpeg.h"
#include "common/image_jxl.h"
#include "common/image_png.h"
#include "common/image_webp.h"

#include <cstdio>
#include <cstring>

namespace brwsr {

namespace {

bool convert_rgba(const usr::ImageRgba& src, Image& out) {
    if (!src.valid()) return false;
    out.width = src.width;
    out.height = src.height;
    out.rgba = src.rgba;
    out.gl_tex_id = 0;
    return true;
}

} // namespace

bool decode_png(const uint8_t* data, size_t len, Image& out) {
    usr::ImageRgba tmp;
    return usr::decode_png(data, len, tmp) && convert_rgba(tmp, out);
}

bool decode_jpeg(const uint8_t* data, size_t len, Image& out) {
    usr::ImageRgba tmp;
    return usr::decode_jpeg(data, len, tmp) && convert_rgba(tmp, out);
}

bool decode_jxl(const uint8_t* data, size_t len, Image& out) {
    usr::ImageRgba tmp;
    return usr::decode_jxl(data, len, tmp) && convert_rgba(tmp, out);
}

bool decode_gif(const uint8_t* data, size_t len, Image& out) {
    usr::ImageRgba tmp;
    return usr::decode_gif(data, len, tmp) && convert_rgba(tmp, out);
}

bool decode_webp(const uint8_t* data, size_t len, Image& out) {
    usr::ImageRgba tmp;
    return usr::decode_webp(data, len, tmp) && convert_rgba(tmp, out);
}

bool decode_bmp(const uint8_t* data, size_t len, Image& out) {
    if (len < 54 || data[0] != 'B' || data[1] != 'M') return false;
    uint32_t off = abi::rd_le32(data + 10);
    int32_t w = static_cast<int32_t>(abi::rd_le32(data + 18));
    int32_t h_raw = static_cast<int32_t>(abi::rd_le32(data + 22));
    uint16_t bpp = abi::rd_le16(data + 28);
    uint32_t comp = abi::rd_le32(data + 30);
    if (w <= 0 || h_raw == 0 || (bpp != 24 && bpp != 32) || comp != 0) return false;
    bool top_down = h_raw < 0;
    int32_t h = top_down ? -h_raw : h_raw;
    if (w > 16384 || h > 16384) return false;
    size_t row_bytes = ((static_cast<size_t>(w) * (bpp / 8) + 3) & ~size_t{3});
    if (off + row_bytes * static_cast<size_t>(h) > len) return false;

    out.width = w;
    out.height = h;
    out.rgba.resize(static_cast<size_t>(w) * h * 4);
    for (int y = 0; y < h; ++y) {
        int sy = top_down ? y : (h - 1 - y);
        const uint8_t* s = data + off + static_cast<size_t>(sy) * row_bytes;
        uint8_t* d = out.rgba.data() + static_cast<size_t>(y) * w * 4;
        for (int x = 0; x < w; ++x) {
            d[0] = s[2]; d[1] = s[1]; d[2] = s[0];
            d[3] = (bpp == 32) ? s[3] : 255;
            s += bpp / 8;
            d += 4;
        }
    }
    return true;
}

bool decode_ppm(const uint8_t* data, size_t len, Image& out) {
    if (len < 11 || data[0] != 'P' || data[1] != '6') return false;
    size_t p = 2;
    auto next_int = [&]() -> int {
        while (p < len) {
            if (data[p] == '#') { while (p < len && data[p] != '\n') ++p; }
            else if (data[p] <= ' ') ++p;
            else break;
        }
        int v = 0;
        while (p < len && data[p] >= '0' && data[p] <= '9') v = v * 10 + (data[p++] - '0');
        return v;
    };
    int w = next_int(), h = next_int(), maxv = next_int();
    if (w <= 0 || h <= 0 || maxv != 255 || p >= len) return false;
    ++p;
    if (p + static_cast<size_t>(w) * h * 3 > len) return false;
    out.width = w;
    out.height = h;
    out.rgba.resize(static_cast<size_t>(w) * h * 4);
    for (size_t i = 0, np = static_cast<size_t>(w) * h; i < np; ++i) {
        out.rgba[i * 4 + 0] = data[p + i * 3 + 0];
        out.rgba[i * 4 + 1] = data[p + i * 3 + 1];
        out.rgba[i * 4 + 2] = data[p + i * 3 + 2];
        out.rgba[i * 4 + 3] = 255;
    }
    return true;
}

bool decode_image(const uint8_t* data, size_t len, Image& out) {
    if (!data || len < 4) return false;
    if (len >= 8 && data[0] == 137 && data[1] == 'P' && data[2] == 'N' && data[3] == 'G')
        return decode_png(data, len, out);
    if (data[0] == 0xFF && data[1] == 0xD8)
        return decode_jpeg(data, len, out);
    if (len >= 12 && std::memcmp(data, "RIFF", 4) == 0 && std::memcmp(data + 8, "WEBP", 4) == 0)
        return decode_webp(data, len, out);
    if (len >= 6 && (std::memcmp(data, "GIF87a", 6) == 0 || std::memcmp(data, "GIF89a", 6) == 0))
        return decode_gif(data, len, out);
    if ((data[0] == 0xFF && data[1] == 0x0A) ||
        (len >= 12 && data[0] == 0 && data[1] == 0 && data[2] == 0 && data[3] == 0x0C &&
         data[4] == 'J' && data[5] == 'X' && data[6] == 'L' && data[7] == ' '))
        return decode_jxl(data, len, out);
    if (data[0] == 'B' && data[1] == 'M')
        return decode_bmp(data, len, out);
    if (data[0] == 'P' && data[1] == '6')
        return decode_ppm(data, len, out);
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
