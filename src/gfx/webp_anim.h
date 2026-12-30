// Standalone RIFF VP8X + ANIM + multi-ANMF Animated WebP compositor (big-endian safe)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "abi/endian.h"
#include "common/image_webp.h"
#include "core/memory_profile.h"
#include "gfx/image.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace brwsr {

namespace webp_anim_detail {

inline uint32_t rd_le24(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16);
}

inline void blend_over_rgba(uint8_t* dst, const uint8_t* src) {
    const uint32_t sa = src[3];
    if (sa == 255u) {
        dst[0] = src[0]; dst[1] = src[1]; dst[2] = src[2]; dst[3] = 255u;
    } else if (sa > 0u) {
        const uint32_t da = dst[3];
        if (da == 0u) {
            dst[0] = src[0]; dst[1] = src[1]; dst[2] = src[2]; dst[3] = static_cast<uint8_t>(sa);
        } else {
            const uint32_t inv_sa = 255u - sa;
            const uint32_t out_a = sa * 255u + da * inv_sa;
            if (out_a == 0u) {
                dst[0] = dst[1] = dst[2] = dst[3] = 0u;
            } else {
                dst[0] = static_cast<uint8_t>((src[0] * sa * 255u + dst[0] * da * inv_sa + out_a / 2u) / out_a);
                dst[1] = static_cast<uint8_t>((src[1] * sa * 255u + dst[1] * da * inv_sa + out_a / 2u) / out_a);
                dst[2] = static_cast<uint8_t>((src[2] * sa * 255u + dst[2] * da * inv_sa + out_a / 2u) / out_a);
                dst[3] = static_cast<uint8_t>((out_a + 127u) / 255u);
            }
        }
    }
}

inline void fill_rect_rgba(std::vector<uint8_t>& canvas, uint32_t cw, uint32_t ch,
                           uint32_t rx, uint32_t ry, uint32_t rw, uint32_t rh,
                           const uint8_t bg[4]) {
    if (rx >= cw || ry >= ch) return;
    const uint32_t x1 = std::min(cw, rx + rw);
    const uint32_t y1 = std::min(ch, ry + rh);
    for (uint32_t y = ry; y < y1; ++y) {
        uint8_t* row = canvas.data() + (static_cast<size_t>(y) * cw + rx) * 4u;
        for (uint32_t x = rx; x < x1; ++x) {
            row[0] = bg[0];
            row[1] = bg[1];
            row[2] = bg[2];
            row[3] = bg[3];
            row += 4;
        }
    }
}

} // namespace webp_anim_detail

// Decodes multi-frame animated WebP (RIFF VP8X + ANIM + >= 2 ANMF chunks) by wrapping
// each ANMF sub-frame payload into a minimal RIFF WEBP container for usr::decode_webp()
// and compositing onto the VP8X canvas with RFC 9649 blending and disposal semantics.
// Returns false if the file does not contain multiple ANMF frames (caller falls back to static decode).
inline bool decode_webp_animated(const uint8_t* data, size_t len, Image& out) {
    using namespace webp_anim_detail;
    if (!data || len < 30) return false;
    if (std::memcmp(data, "RIFF", 4) != 0 || std::memcmp(data + 8, "WEBP", 4) != 0) return false;

    struct AnmfChunk {
        size_t offset = 0;
        size_t size = 0;
    };

    bool has_vp8x = false;
    bool vp8x_has_alpha = false;
    uint32_t canvas_w = 0;
    uint32_t canvas_h = 0;
    uint8_t bg_rgba[4] = {0, 0, 0, 0};
    uint32_t loop_count = 0;
    std::vector<AnmfChunk> anmfs;

    size_t pos = 12;
    while (pos + 8 <= len) {
        const uint8_t* fourcc = data + pos;
        uint32_t csz = abi::rd_le32(data + pos + 4);
        pos += 8;
        if (csz > len - pos) break;
        const uint8_t* payload = data + pos;

        if (std::memcmp(fourcc, "VP8X", 4) == 0 && csz >= 10) {
            has_vp8x = true;
            vp8x_has_alpha = (payload[0] & 0x10u) != 0;
            canvas_w = 1u + rd_le24(payload + 4);
            canvas_h = 1u + rd_le24(payload + 7);
        } else if (std::memcmp(fourcc, "ANIM", 4) == 0 && csz >= 6) {
            // RFC 9649 §2.7.1: ANIM background color is stored in [B, G, R, A] byte order
            bg_rgba[0] = payload[2]; // R
            bg_rgba[1] = payload[1]; // G
            bg_rgba[2] = payload[0]; // B
            bg_rgba[3] = payload[3]; // A
            loop_count = abi::rd_le16(payload + 4);
        } else if (std::memcmp(fourcc, "ANMF", 4) == 0 && csz > 16) {
            anmfs.push_back({pos, static_cast<size_t>(csz)});
        }

        size_t step = static_cast<size_t>(csz) + (csz & 1u);
        if (step > len - pos) break;
        pos += step;
    }

    if (!has_vp8x || anmfs.size() < 2u) return false;
    if (canvas_w == 0 || canvas_h == 0 || canvas_w > 16384 || canvas_h > 16384 ||
        static_cast<uint64_t>(canvas_w) * canvas_h > 67108864ULL) {
        return false;
    }

    // Per browser / libwebp WebPAnimDecoder consensus, alpha-enabled animated WebPs
    // clear unused/disposed canvas regions to transparent black instead of opaque ANIM hint bg.
    if (vp8x_has_alpha) {
        bg_rgba[0] = bg_rgba[1] = bg_rgba[2] = bg_rgba[3] = 0;
    }

    const size_t canvas_bytes = static_cast<size_t>(canvas_w) * canvas_h * 4u;
    constexpr size_t kMaxFrameCap = 4096u;
    const size_t max_total_bytes = std::max<size_t>(4u * 1024u * 1024u, active_memory_profile().image_cache_bytes / 2u);

    std::vector<uint8_t> canvas(canvas_bytes, 0);
    fill_rect_rgba(canvas, canvas_w, canvas_h, 0, 0, canvas_w, canvas_h, bg_rgba);

    std::vector<ImageFrame> frames;
    frames.reserve(std::min(anmfs.size(), kMaxFrameCap));
    std::vector<uint8_t> sub_riff;

    for (size_t i = 0; i < anmfs.size() && frames.size() < kMaxFrameCap; ++i) {
        const uint8_t* p = data + anmfs[i].offset;
        const size_t csz = anmfs[i].size;
        if (csz <= 16u) continue;

        const uint32_t fx = rd_le24(p + 0) * 2u;
        const uint32_t fy = rd_le24(p + 3) * 2u;
        const uint32_t fw = 1u + rd_le24(p + 6);
        const uint32_t fh = 1u + rd_le24(p + 9);
        uint32_t duration_ms = rd_le24(p + 12);
        const uint8_t flags = p[15];
        const bool no_blend = (flags & 0x02u) != 0;   // 0 = alpha-blend (SRC_OVER), 1 = overwrite (SRC)
        const bool dispose_bg = (flags & 0x01u) != 0; // 0 = none, 1 = clear to ANIM bg color

        const size_t sub_len = csz - 16u;
        sub_riff.resize(12u + sub_len);
        std::memcpy(sub_riff.data(), "RIFF", 4);
        abi::wr_le32(sub_riff.data() + 4, static_cast<uint32_t>(4u + sub_len));
        std::memcpy(sub_riff.data() + 8, "WEBP", 4);
        std::memcpy(sub_riff.data() + 12, p + 16, sub_len);

        usr::ImageRgba sub;
        if (!usr::decode_webp(sub_riff.data(), sub_riff.size(), sub) || !sub.valid()) {
            if (frames.empty()) return false;
            break;
        }

        const uint32_t copy_w = std::min(fw, static_cast<uint32_t>(sub.width));
        const uint32_t copy_h = std::min(fh, static_cast<uint32_t>(sub.height));
        if (fx < canvas_w && fy < canvas_h) {
            const uint32_t max_x = std::min(copy_w, canvas_w - fx);
            const uint32_t max_y = std::min(copy_h, canvas_h - fy);
            for (uint32_t y = 0; y < max_y; ++y) {
                uint8_t* drow = canvas.data() + (static_cast<size_t>(fy + y) * canvas_w + fx) * 4u;
                const uint8_t* srow = sub.rgba.data() + static_cast<size_t>(y) * sub.width * 4u;
                if (no_blend) {
                    std::memcpy(drow, srow, static_cast<size_t>(max_x) * 4u);
                } else {
                    for (uint32_t x = 0; x < max_x; ++x) {
                        blend_over_rgba(drow + static_cast<size_t>(x) * 4u,
                                        srow + static_cast<size_t>(x) * 4u);
                    }
                }
            }
        }

        if (duration_ms < 10u) duration_ms = 10u;
        frames.push_back({canvas, duration_ms});

        if (dispose_bg) {
            fill_rect_rgba(canvas, canvas_w, canvas_h, fx, fy, fw, fh, bg_rgba);
        }

        if (canvas_bytes > 0 && (frames.size() + 1u) > max_total_bytes / canvas_bytes) break;
    }

    if (frames.empty()) return false;

    out = Image{};
    out.width = static_cast<int>(canvas_w);
    out.height = static_cast<int>(canvas_h);
    if (frames.size() > 1u) {
        if (canvas_bytes > 256u) {
            out.rgba = std::move(frames[0].rgba);
            out.rgba_frame_slot = 0u;
        } else {
            out.rgba = frames[0].rgba;
        }
        out.frames = std::move(frames);
        out.loop_count = loop_count;
    } else {
        out.rgba = std::move(frames[0].rgba);
    }
    return out.valid();
}

} // namespace brwsr
