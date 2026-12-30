// Image codec facade backed by krnl shared PNG/APNG, JPEG, JPEG XL, GIF, WebP, BMP, and PPM decoders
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

struct ImageFrame {
    std::vector<uint8_t> rgba; // width * height * 4 straight RGBA8
    uint32_t delay_ms = 100;   // frame duration in milliseconds
};

struct Image {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> rgba; // width * height * 4 straight RGBA8 (byte-order)
    uint32_t gl_tex_id = 0;    // lazily uploaded GPU texture handle

    std::vector<ImageFrame> frames; // empty for static images; >= 2 frames for animated images
    uint32_t loop_count = 0;        // 0 = infinite loop
    size_t   current_frame = 0;
    uint32_t completed_loops = 0;
    double   anim_elapsed_ms = 0.0;
    uint64_t anim_version = 0;      // incremented whenever rgba changes to a new frame
    uint64_t gl_tex_version = 0;    // tracks GPU texture sync for glTexSubImage2D

    bool valid() const { return width > 0 && height > 0 && rgba.size() == static_cast<size_t>(width) * height * 4; }
    bool is_animated() const { return frames.size() > 1; }

    bool advance_animation(double dt_ms) {
        if (frames.size() <= 1 || dt_ms <= 0.0) return false;
        if (loop_count > 0 && completed_loops >= loop_count) return false;
        if (current_frame >= frames.size()) current_frame = 0;

        anim_elapsed_ms += dt_ms;
        const size_t prev_frame = current_frame;
        int guard = 0;
        while (guard++ < 1024) {
            uint32_t d = frames[current_frame].delay_ms;
            if (d < 10u) d = 10u; // >= 10ms floor so animations never spin at 1000 FPS
            const double delay = static_cast<double>(d);
            if (anim_elapsed_ms < delay) break;
            anim_elapsed_ms -= delay;
            if (current_frame + 1u < frames.size()) {
                ++current_frame;
            } else {
                ++completed_loops;
                if (loop_count > 0 && completed_loops >= loop_count) {
                    anim_elapsed_ms = 0.0;
                    break;
                }
                current_frame = 0;
            }
        }

        if (current_frame != prev_frame) {
            rgba = frames[current_frame].rgba;
            ++anim_version;
            return true;
        }
        return false;
    }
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
