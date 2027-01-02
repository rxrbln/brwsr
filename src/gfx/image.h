// Image codec facade backed by krnl shared PNG/APNG, JPEG, JPEG XL, GIF, WebP, BMP, and PPM decoders
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "core/color.h"
#include "css/svg_values.h"
#include "gfx/gl_tex_retire.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#ifndef BRWSR_KRNL
#include <mutex>
#endif
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace brwsr {

struct Node;
struct Document;
struct CustomPropMap;

void retire_image_id(uint64_t image_id);
void drain_retired_image_ids(std::vector<uint64_t>& out);

// What an <svg> element gets from the style of the page.
struct SvgColors {
    Color current = Color::black();
    Color fill = Color::black(); // clear for `none`
    bool  fill_is_current = false;
    bool  dark = false; // the color scheme
    SvgValuesRef values = {}; // strokes and the rest
    float zoom = 1.0f; // pixels for a user unit, if nothing else gives the scale
    bool  operator==(const SvgColors&) const = default;
};

// How far the picture of an <svg> with overflow: visible goes beyond its box, in pixels
struct SvgReach {
    int left = 0, top = 0, right = 0, bottom = 0;
    bool operator==(const SvgReach&) const = default;
};

struct DeferredSvgSpec {
    std::shared_ptr<const Node> node; // deep-cloned detached <svg> subtree (owner_doc == nullptr)
    int         target_w = 0;
    int         target_h = 0;
    bool        open = false; // overflow: visible
    SvgColors   colors;
    std::shared_ptr<const CustomPropMap> vars;
};

struct Image;
class FontEngine;

// Text of an SVG file and what svg_at_size() made of it, or its elements for <use>
struct SvgDocument {
    struct FileUse {
        std::string href;
        std::weak_ptr<const Image> file; // the cache of the page holds it, files may refer to each other
    };
    std::string xml;
    std::string url;                     // of `tree`
    std::shared_ptr<const Document> tree;
    mutable std::unordered_map<const Node*, FileUse> uses; // of `tree`, those with another file
    bool has_text = false;               // which needs the fonts
    mutable std::atomic<FontEngine*> fonts{nullptr};
    struct Size {
        std::shared_ptr<Image> image;
        bool with_text = false;
    };
    mutable std::vector<Size> sizes;
    void use_fonts(FontEngine* engine) const { fonts.store(engine, std::memory_order_relaxed); }
#ifndef BRWSR_KRNL
    mutable std::mutex mu;
#endif
};

struct ImageFrame {
    std::vector<uint8_t> rgba; // width * height * 4 straight RGBA8
    uint32_t delay_ms = 100;   // frame duration in milliseconds
};

// Which sizes and whether a ratio come from the picture (CSS Images 3, 4.1). An SVG may lack them: `width` and
// `height` of its Image are then those in 300x150.
struct NaturalSize {
    bool w = true, h = true, ratio = true;
    bool ratio_only() const { return ratio && !w && !h; }
};

struct Image {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> rgba; // width * height * 4 straight RGBA8 (byte-order)
    uint32_t gl_tex_id = 0;          // lazily uploaded GPU texture handle (owned; retired by ~Image())
    uint32_t external_gl_tex_id = 0; // non-owning GPU texture handle (e.g. WebGL FBO color tex; NOT retired by ~Image())
    bool     external_gl_flip_y = false;
    uint64_t image_id = next_unique_image_id();
    std::atomic<uint32_t> content_version{1};

    std::vector<ImageFrame> frames; // empty for static images; >= 2 immutable frames for animated images
    uint32_t loop_count = 0;        // 0 = infinite loop
    std::atomic<size_t> current_frame{0}; // atomically published frame index (frames[i].rgba is immutable after decode)
    uint32_t completed_loops = 0;
    double   anim_elapsed_ms = 0.0;
    std::atomic<uint64_t> anim_version{0}; // incremented whenever active frame or canvas content changes
    uint64_t gl_tex_version = 0;    // tracks GPU texture sync for glTexSubImage2D
    uint64_t gl_mip_version = 0;    // gl_tex_version + 1 for which the mip levels were built
    NaturalSize natural;
    SvgReach svg_reach;
    bool     origin_clean = true;    // HTML 4.12.5.1.20: scripts may read the pixels
    bool     published = false;      // a display list holds it: a canvas must continue on a copy (page thread only)
    std::atomic<bool> has_deferred_svg{false}; // true while deferred_svg awaits materialization
    std::shared_ptr<const DeferredSvgSpec> deferred_svg; // guarded by pixels_mu when has_deferred_svg is set
    std::shared_ptr<const std::vector<uint8_t>> encoded; // the file, from which dropped pixels come back
    size_t counted_bytes = 0;                  // part of droppable_bytes
    mutable std::atomic<uint32_t> last_paint{0}; // paint_clock of that time
    static inline std::atomic<uint32_t> paint_clock{1};
    static inline std::atomic<size_t> droppable_bytes{0}; // pixels of all images that have `encoded`
    std::shared_ptr<const SvgDocument> svg_doc; // set for SVG files, which svg_at_size() can draw at any size
#ifndef BRWSR_KRNL
    mutable std::mutex pixels_mu; // guards width/height/rgba/deferred_svg across engine & render threads
#endif

    Image() = default;

    ~Image() {
        droppable_bytes.fetch_sub(counted_bytes, std::memory_order_relaxed);
        if (image_id != 0) {
            retire_image_id(image_id);
            image_id = 0;
        }
        if (gl_tex_id != 0) {
            retire_gl_texture(gl_tex_id);
            gl_tex_id = 0;
        }
    }

    // A copy has pixels of its own and keeps them
    Image(const Image& o)
        : image_id(next_unique_image_id()) {
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(o.pixels_mu);
#endif
        o.restore_unlocked();
        width = o.width;
        height = o.height;
        rgba = o.rgba;
        gl_tex_id = 0;
        external_gl_tex_id = o.external_gl_tex_id;
        external_gl_flip_y = o.external_gl_flip_y;
        content_version.store(o.content_version.load(std::memory_order_acquire), std::memory_order_relaxed);
        frames = o.frames;
        loop_count = o.loop_count;
        current_frame.store(o.current_frame.load(std::memory_order_acquire), std::memory_order_relaxed);
        completed_loops = o.completed_loops;
        anim_elapsed_ms = o.anim_elapsed_ms;
        anim_version.store(o.anim_version.load(std::memory_order_acquire), std::memory_order_relaxed);
        gl_tex_version = 0;
        gl_mip_version = 0;
        natural = o.natural;
        svg_reach = o.svg_reach;
        origin_clean = o.origin_clean;
        deferred_svg = o.deferred_svg;
        svg_doc = o.svg_doc;
        has_deferred_svg.store(o.has_deferred_svg.load(std::memory_order_acquire), std::memory_order_relaxed);
    }

    Image& operator=(const Image& o) {
        if (this == &o) return *this;
#ifndef BRWSR_KRNL
        std::scoped_lock lk(pixels_mu, o.pixels_mu);
#endif
        if (image_id != 0) retire_image_id(image_id);
        if (gl_tex_id != 0) {
            retire_gl_texture(gl_tex_id);
            gl_tex_id = 0;
        }
        o.restore_unlocked();
        forget_encoded();
        width = o.width;
        height = o.height;
        rgba = o.rgba;
        external_gl_tex_id = o.external_gl_tex_id;
        external_gl_flip_y = o.external_gl_flip_y;
        image_id = next_unique_image_id();
        content_version.store(o.content_version.load(std::memory_order_acquire), std::memory_order_relaxed);
        frames = o.frames;
        loop_count = o.loop_count;
        current_frame.store(o.current_frame.load(std::memory_order_acquire), std::memory_order_relaxed);
        completed_loops = o.completed_loops;
        anim_elapsed_ms = o.anim_elapsed_ms;
        anim_version.store(o.anim_version.load(std::memory_order_acquire), std::memory_order_relaxed);
        gl_tex_version = 0;
        gl_mip_version = 0;
        natural = o.natural;
        svg_reach = o.svg_reach;
        origin_clean = o.origin_clean;
        deferred_svg = o.deferred_svg;
        svg_doc = o.svg_doc;
        has_deferred_svg.store(o.has_deferred_svg.load(std::memory_order_acquire), std::memory_order_relaxed);
        return *this;
    }

    Image(Image&& o) noexcept
        : width(o.width),
          height(o.height),
          rgba(std::move(o.rgba)),
          gl_tex_id(o.gl_tex_id),
          external_gl_tex_id(o.external_gl_tex_id),
          external_gl_flip_y(o.external_gl_flip_y),
          image_id(o.image_id),
          content_version(o.content_version.load(std::memory_order_relaxed)),
          frames(std::move(o.frames)),
          loop_count(o.loop_count),
          current_frame(o.current_frame.load(std::memory_order_relaxed)),
          completed_loops(o.completed_loops),
          anim_elapsed_ms(o.anim_elapsed_ms),
          anim_version(o.anim_version.load(std::memory_order_relaxed)),
          gl_tex_version(o.gl_tex_version),
          gl_mip_version(o.gl_mip_version),
          natural(o.natural),
          svg_reach(o.svg_reach),
          origin_clean(o.origin_clean),
          has_deferred_svg(o.has_deferred_svg.load(std::memory_order_relaxed)),
          deferred_svg(std::move(o.deferred_svg)),
          svg_doc(std::move(o.svg_doc)) {
        take_encoded(o);
        o.image_id = 0;
        o.gl_tex_id = 0;
        o.external_gl_tex_id = 0;
        o.external_gl_flip_y = false;
        o.gl_tex_version = 0;
        o.gl_mip_version = 0;
        o.width = 0;
        o.height = 0;
        o.current_frame.store(0, std::memory_order_relaxed);
        o.has_deferred_svg.store(false, std::memory_order_relaxed);
        o.deferred_svg.reset();
    }

    Image& operator=(Image&& o) noexcept {
        if (this == &o) return *this;
        if (image_id != 0) retire_image_id(image_id);
        if (gl_tex_id != 0) {
            retire_gl_texture(gl_tex_id);
            gl_tex_id = 0;
        }
        forget_encoded();
        take_encoded(o);
        width = o.width;
        height = o.height;
        rgba = std::move(o.rgba);
        gl_tex_id = o.gl_tex_id;
        external_gl_tex_id = o.external_gl_tex_id;
        external_gl_flip_y = o.external_gl_flip_y;
        image_id = o.image_id;
        content_version.store(o.content_version.load(std::memory_order_relaxed), std::memory_order_relaxed);
        frames = std::move(o.frames);
        loop_count = o.loop_count;
        current_frame.store(o.current_frame.load(std::memory_order_relaxed), std::memory_order_relaxed);
        completed_loops = o.completed_loops;
        anim_elapsed_ms = o.anim_elapsed_ms;
        anim_version.store(o.anim_version.load(std::memory_order_relaxed), std::memory_order_relaxed);
        gl_tex_version = o.gl_tex_version;
        gl_mip_version = o.gl_mip_version;
        natural = o.natural;
        svg_reach = o.svg_reach;
        origin_clean = o.origin_clean;
        has_deferred_svg.store(o.has_deferred_svg.load(std::memory_order_relaxed), std::memory_order_relaxed);
        deferred_svg = std::move(o.deferred_svg);
        svg_doc = std::move(o.svg_doc);
        o.image_id = 0;
        o.gl_tex_id = 0;
        o.external_gl_tex_id = 0;
        o.external_gl_flip_y = false;
        o.gl_tex_version = 0;
        o.gl_mip_version = 0;
        o.width = 0;
        o.height = 0;
        o.current_frame.store(0, std::memory_order_relaxed);
        o.has_deferred_svg.store(false, std::memory_order_relaxed);
        o.deferred_svg.reset();
        return *this;
    }

    bool valid_unlocked() const {
        if (width <= 0 || height <= 0) return false;
        return active_rgba().size() == static_cast<size_t>(width) * static_cast<size_t>(height) * 4u;
    }
    // Whether there are pixels to read; decodes them again if they were dropped.
    bool valid() const {
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(pixels_mu);
#endif
        return restore_unlocked();
    }
    bool dropped_unlocked() const { return encoded && rgba.empty() && width > 0 && height > 0; }
    // With pixels_mu held: valid_unlocked() after decoding dropped pixels again.
    bool restore_unlocked() const;
    void stamp_paint() const { last_paint.store(paint_clock.load(std::memory_order_relaxed), std::memory_order_relaxed); }

    // Keeps the file, so that the pixels may be dropped. Not for animations.
    void set_encoded(std::shared_ptr<const std::vector<uint8_t>> file) {
        if (!file || frames.size() > 1u || file->size() >= rgba.size()) return;
        forget_encoded();
        encoded = std::move(file);
        count_pixels();
    }
    void drop_pixels() {
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(pixels_mu);
#endif
        if (!encoded) return;
        std::vector<uint8_t>().swap(rgba);
        count_pixels();
    }
    void count_pixels() {
        droppable_bytes.fetch_add(rgba.size() - counted_bytes, std::memory_order_relaxed);
        counted_bytes = rgba.size();
    }
    void forget_encoded() {
        encoded.reset();
        droppable_bytes.fetch_sub(counted_bytes, std::memory_order_relaxed);
        counted_bytes = 0;
    }
    void take_encoded(Image& o) {
        encoded = std::move(o.encoded);
        counted_bytes = std::exchange(o.counted_bytes, 0);
    }
    bool has_content_unlocked() const {
        return (has_deferred_svg.load(std::memory_order_acquire) && width > 0 && height > 0) || dropped_unlocked() || valid_unlocked();
    }
    // The same without decoding
    bool has_content() const {
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(pixels_mu);
#endif
        return has_content_unlocked();
    }
    bool is_animated() const { return frames.size() > 1u; }
    // Lock-free concurrent-safe pixel snapshot: static images incur zero atomic overhead;
    // animated images atomically index immutable per-frame storage so advance_animation()
    // never mutates, swaps, or reallocates a buffer under a concurrent paint/upload thread.
    const std::vector<uint8_t>& active_rgba() const {
        if (frames.size() > 1u) {
            const size_t idx = current_frame.load(std::memory_order_acquire);
            if (idx < frames.size()) return frames[idx].rgba;
        }
        return rgba;
    }
    const std::vector<uint8_t>& frame_rgba(size_t idx) const {
        return frames[idx].rgba;
    }

    bool advance_animation(double dt_ms) {
        if (frames.size() <= 1u || dt_ms <= 0.0) return false;
        if (loop_count > 0 && completed_loops >= loop_count) return false;
        size_t next_frame = current_frame.load(std::memory_order_relaxed);
        if (next_frame >= frames.size()) next_frame = 0;

        anim_elapsed_ms += dt_ms;
        const size_t prev_frame = next_frame;
        int guard = 0;
        while (guard++ < 1024) {
            uint32_t d = frames[next_frame].delay_ms;
            if (d < 10u) d = 10u; // >= 10ms floor so animations never spin at 1000 FPS
            const double delay = static_cast<double>(d);
            if (anim_elapsed_ms < delay) break;
            anim_elapsed_ms -= delay;
            if (next_frame + 1u < frames.size()) {
                ++next_frame;
            } else {
                ++completed_loops;
                if (loop_count > 0 && completed_loops >= loop_count) {
                    anim_elapsed_ms = 0.0;
                    break;
                }
                next_frame = 0;
            }
        }

        if (next_frame != prev_frame) {
            // Publish new frame index before incrementing versions so readers that observe
            // the updated version with acquire ordering always see >= next_frame.
            current_frame.store(next_frame, std::memory_order_release);
            anim_version.fetch_add(1u, std::memory_order_release);
            content_version.fetch_add(1u, std::memory_order_release);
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
