// Dependency-free PNG (krnl decompress), BMP, and PPM image decoder & writer
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/image.h"

#include "abi/endian.h"
#include "common/decompress.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace brwsr {

namespace {

uint8_t paeth(uint8_t a, uint8_t b, uint8_t c) {
    int p = static_cast<int>(a) + b - c;
    int pa = std::abs(p - a), pb = std::abs(p - b), pc = std::abs(p - c);
    if (pa <= pb && pa <= pc) return a;
    return (pb <= pc) ? b : c;
}

} // namespace

bool decode_png(const uint8_t* data, size_t len, Image& out) {
    static constexpr uint8_t kSig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    if (len < 33 || std::memcmp(data, kSig, 8) != 0) return false;

    uint32_t w = 0, h = 0;
    uint8_t depth = 0, ctype = 0, interlace = 0;
    std::vector<uint8_t> idat, plte, trns;

    size_t pos = 8;
    while (pos + 12 <= len) {
        uint32_t clen = abi::rd_be32(data + pos);
        const uint8_t* type = data + pos + 4;
        pos += 8;
        if (pos + clen + 4 > len) break;
        const uint8_t* payload = data + pos;

        if (std::memcmp(type, "IHDR", 4) == 0 && clen >= 13) {
            w = abi::rd_be32(payload);
            h = abi::rd_be32(payload + 4);
            depth = payload[8];
            ctype = payload[9];
            interlace = payload[12];
        } else if (std::memcmp(type, "PLTE", 4) == 0) {
            plte.assign(payload, payload + clen);
        } else if (std::memcmp(type, "tRNS", 4) == 0) {
            trns.assign(payload, payload + clen);
        } else if (std::memcmp(type, "IDAT", 4) == 0) {
            idat.insert(idat.end(), payload, payload + clen);
        } else if (std::memcmp(type, "IEND", 4) == 0) {
            break;
        }
        pos += clen + 4;
    }

    if (w == 0 || h == 0 || w > 8192 || h > 8192 || interlace != 0 || idat.empty()) return false;
    if (depth != 8) return false;

    int spp = 0;
    if (ctype == 0) spp = 1;      // Grayscale
    else if (ctype == 2) spp = 3; // RGB
    else if (ctype == 3) spp = 1; // Indexed
    else if (ctype == 4) spp = 2; // Gray+Alpha
    else if (ctype == 6) spp = 4; // RGBA
    else return false;

    const size_t stride = static_cast<size_t>(w) * spp;
    const size_t raw_size = (stride + 1) * h;
    std::vector<uint8_t> raw(raw_size);
    size_t actual = 0;
    if (!usr::inflate_zlib(idat.data(), idat.size(), raw.data(), raw.size(), &actual) || actual < raw_size)
        return false;

    // Unfilter PNG scanlines in-place into recon
    std::vector<uint8_t> recon(stride * h);
    for (uint32_t y = 0; y < h; ++y) {
        uint8_t f = raw[y * (stride + 1)];
        const uint8_t* src = raw.data() + y * (stride + 1) + 1;
        uint8_t* dst = recon.data() + y * stride;
        const uint8_t* prev = (y > 0) ? (recon.data() + (y - 1) * stride) : nullptr;

        for (size_t x = 0; x < stride; ++x) {
            uint8_t a = (x >= static_cast<size_t>(spp)) ? dst[x - spp] : 0;
            uint8_t b = prev ? prev[x] : 0;
            uint8_t c = (prev && x >= static_cast<size_t>(spp)) ? prev[x - spp] : 0;
            uint8_t v = src[x];
            switch (f) {
            case 0: dst[x] = v; break;
            case 1: dst[x] = static_cast<uint8_t>(v + a); break;
            case 2: dst[x] = static_cast<uint8_t>(v + b); break;
            case 3: dst[x] = static_cast<uint8_t>(v + ((static_cast<int>(a) + b) >> 1)); break;
            case 4: dst[x] = static_cast<uint8_t>(v + paeth(a, b, c)); break;
            default: return false;
            }
        }
    }

    out.width = static_cast<int>(w);
    out.height = static_cast<int>(h);
    out.rgba.resize(static_cast<size_t>(w) * h * 4);
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t* s = recon.data() + y * stride;
        uint8_t* d = out.rgba.data() + static_cast<size_t>(y) * w * 4;
        for (uint32_t x = 0; x < w; ++x) {
            if (ctype == 6) {
                d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = s[3];
            } else if (ctype == 2) {
                d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = 255;
            } else if (ctype == 0) {
                d[0] = d[1] = d[2] = s[0]; d[3] = 255;
            } else if (ctype == 4) {
                d[0] = d[1] = d[2] = s[0]; d[3] = s[1];
            } else if (ctype == 3) {
                size_t idx = static_cast<size_t>(s[0]) * 3;
                if (idx + 2 < plte.size()) {
                    d[0] = plte[idx]; d[1] = plte[idx + 1]; d[2] = plte[idx + 2];
                } else {
                    d[0] = d[1] = d[2] = 0;
                }
                d[3] = (s[0] < trns.size()) ? trns[s[0]] : 255;
            }
            s += spp;
            d += 4;
        }
    }
    return true;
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
    if (w > 8192 || h > 8192) return false;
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
    ++p; // single whitespace byte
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
    if (!data || len < 8) return false;
    if (data[0] == 137 && data[1] == 'P' && data[2] == 'N' && data[3] == 'G')
        return decode_png(data, len, out);
    if (data[0] == 'B' && data[1] == 'M')
        return decode_bmp(data, len, out);
    if (data[0] == 'P' && data[1] == '6')
        return decode_ppm(data, len, out);
    return false;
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
