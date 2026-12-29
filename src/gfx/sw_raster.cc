// Fast antialiased software 2D DisplayList rasterizer implementation
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/sw_raster.h"
#include "abi/utf8.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace brwsr {

namespace {

struct IClip {
    int x0, y0, x1, y1;
    IClip intersect(const IClip& o) const {
        return {std::max(x0, o.x0), std::max(y0, o.y0), std::min(x1, o.x1), std::min(y1, o.y1)};
    }
    bool empty() const { return x0 >= x1 || y0 >= y1; }
};

inline void blend_px(uint8_t* dst, uint8_t sr, uint8_t sg, uint8_t sb, uint8_t sa) {
    if (sa == 0) return;
    if (sa == 255) {
        dst[0] = sr; dst[1] = sg; dst[2] = sb; dst[3] = 255;
        return;
    }
    uint32_t a = sa, inv = 255u - a;
    dst[0] = static_cast<uint8_t>((sr * a + dst[0] * inv + 127u) / 255u);
    dst[1] = static_cast<uint8_t>((sg * a + dst[1] * inv + 127u) / 255u);
    dst[2] = static_cast<uint8_t>((sb * a + dst[2] * inv + 127u) / 255u);
    dst[3] = 255;
}

// Signed distance to axis-aligned rounded box centered at origin with half-extents (hx, hy) and corner radius r
inline float sd_rounded_box(float px, float py, float hx, float hy, float r) {
    float qx = std::fabs(px) - hx + r;
    float qy = std::fabs(py) - hy + r;
    float mx = std::max(qx, 0.0f), my = std::max(qy, 0.0f);
    return std::min(std::max(qx, qy), 0.0f) + std::sqrt(mx * mx + my * my) - r;
}

void draw_fill_rect(uint8_t* fb, int w, const IClip& clip, Rect r, Color c, float radius, float opacity) {
    uint8_t a = clamp_u8(static_cast<float>(c.a) * opacity);
    if (a == 0 || r.empty()) return;

    int x0 = std::max(clip.x0, static_cast<int>(std::floor(r.x)));
    int y0 = std::max(clip.y0, static_cast<int>(std::floor(r.y)));
    int x1 = std::min(clip.x1, static_cast<int>(std::ceil(r.x + r.w)));
    int y1 = std::min(clip.y1, static_cast<int>(std::ceil(r.y + r.h)));
    if (x0 >= x1 || y0 >= y1) return;

    float rad = std::clamp(radius, 0.0f, std::min(r.w, r.h) * 0.5f);
    if (rad < 0.5f) {
        // Fast path for non-rounded rect
        for (int y = y0; y < y1; ++y) {
            uint8_t* row = fb + (static_cast<size_t>(y) * w + x0) * 4;
            if (a == 255) {
                for (int x = x0; x < x1; ++x, row += 4) {
                    row[0] = c.r; row[1] = c.g; row[2] = c.b; row[3] = 255;
                }
            } else {
                for (int x = x0; x < x1; ++x, row += 4)
                    blend_px(row, c.r, c.g, c.b, a);
            }
        }
        return;
    }

    float cx = r.x + r.w * 0.5f, cy = r.y + r.h * 0.5f;
    float hx = r.w * 0.5f, hy = r.h * 0.5f;
    for (int y = y0; y < y1; ++y) {
        uint8_t* row = fb + (static_cast<size_t>(y) * w + x0) * 4;
        float py = (static_cast<float>(y) + 0.5f) - cy;
        for (int x = x0; x < x1; ++x, row += 4) {
            float px = (static_cast<float>(x) + 0.5f) - cx;
            float d = sd_rounded_box(px, py, hx, hy, rad);
            if (d <= -0.5f) {
                blend_px(row, c.r, c.g, c.b, a);
            } else if (d < 0.5f) {
                float cov = 0.5f - d;
                blend_px(row, c.r, c.g, c.b, clamp_u8(static_cast<float>(a) * cov));
            }
        }
    }
}

void draw_shadow_rect(uint8_t* fb, int w, const IClip& clip, const DrawCmd& cmd) {
    float blur = std::max(1.0f, cmd.blur);
    Rect r = cmd.rect;
    int pad = static_cast<int>(std::ceil(blur * 1.5f));
    int x0 = std::max(clip.x0, static_cast<int>(std::floor(r.x)) - pad);
    int y0 = std::max(clip.y0, static_cast<int>(std::floor(r.y)) - pad);
    int x1 = std::min(clip.x1, static_cast<int>(std::ceil(r.x + r.w)) + pad);
    int y1 = std::min(clip.y1, static_cast<int>(std::ceil(r.y + r.h)) + pad);
    if (x0 >= x1 || y0 >= y1) return;

    float cx = r.x + r.w * 0.5f, cy = r.y + r.h * 0.5f;
    float hx = r.w * 0.5f, hy = r.h * 0.5f;
    float rad = std::clamp(cmd.radius, 0.0f, std::min(hx, hy));
    float base_a = static_cast<float>(cmd.color.a) * cmd.opacity;

    for (int y = y0; y < y1; ++y) {
        uint8_t* row = fb + (static_cast<size_t>(y) * w + x0) * 4;
        float py = (static_cast<float>(y) + 0.5f) - cy;
        for (int x = x0; x < x1; ++x, row += 4) {
            float px = (static_cast<float>(x) + 0.5f) - cx;
            float d = sd_rounded_box(px, py, hx, hy, rad);
            if (d < blur) {
                float t = std::clamp(1.0f - (d + blur * 0.25f) / (blur * 1.25f), 0.0f, 1.0f);
                uint8_t a = clamp_u8(base_a * t * t);
                if (a) blend_px(row, cmd.color.r, cmd.color.g, cmd.color.b, a);
            }
        }
    }
}

void draw_border_rect(uint8_t* fb, int w, const IClip& clip, const DrawCmd& cmd) {
    Rect r = cmd.rect;
    float rad = std::clamp(cmd.radius, 0.0f, std::min(r.w, r.h) * 0.5f);
    if (rad < 0.5f) {
        if (cmd.bt > 0) draw_fill_rect(fb, w, clip, {r.x, r.y, r.w, cmd.bt}, cmd.ct, 0, cmd.opacity);
        if (cmd.bb > 0) draw_fill_rect(fb, w, clip, {r.x, r.y + r.h - cmd.bb, r.w, cmd.bb}, cmd.cb, 0, cmd.opacity);
        if (cmd.bl > 0) draw_fill_rect(fb, w, clip, {r.x, r.y, cmd.bl, r.h}, cmd.cl, 0, cmd.opacity);
        if (cmd.br > 0) draw_fill_rect(fb, w, clip, {r.x + r.w - cmd.br, r.y, cmd.br, r.h}, cmd.cr, 0, cmd.opacity);
        return;
    }

    float bw = std::max({cmd.bt, cmd.br, cmd.bb, cmd.bl});
    Color c = !cmd.ct.transparent() ? cmd.ct : cmd.cl;
    uint8_t a = clamp_u8(static_cast<float>(c.a) * cmd.opacity);
    if (a == 0 || bw <= 0.0f) return;

    int x0 = std::max(clip.x0, static_cast<int>(std::floor(r.x)));
    int y0 = std::max(clip.y0, static_cast<int>(std::floor(r.y)));
    int x1 = std::min(clip.x1, static_cast<int>(std::ceil(r.x + r.w)));
    int y1 = std::min(clip.y1, static_cast<int>(std::ceil(r.y + r.h)));
    float cx = r.x + r.w * 0.5f, cy = r.y + r.h * 0.5f;
    float hx = r.w * 0.5f, hy = r.h * 0.5f;
    float ihx = std::max(0.0f, hx - bw), ihy = std::max(0.0f, hy - bw);
    float irad = std::max(0.0f, rad - bw);

    for (int y = y0; y < y1; ++y) {
        uint8_t* row = fb + (static_cast<size_t>(y) * w + x0) * 4;
        float py = (static_cast<float>(y) + 0.5f) - cy;
        for (int x = x0; x < x1; ++x, row += 4) {
            float px = (static_cast<float>(x) + 0.5f) - cx;
            float d_out = sd_rounded_box(px, py, hx, hy, rad);
            float d_in = sd_rounded_box(px, py, ihx, ihy, irad);
            float cov_out = std::clamp(0.5f - d_out, 0.0f, 1.0f);
            float cov_in = std::clamp(0.5f - d_in, 0.0f, 1.0f);
            float cov = std::max(0.0f, cov_out - cov_in);
            if (cov > 0.0f) blend_px(row, c.r, c.g, c.b, clamp_u8(static_cast<float>(a) * cov));
        }
    }
}

void draw_text(uint8_t* fb, int w, const IClip& clip, const DrawCmd& cmd, FontEngine& fonts) {
    FontMetrics fm = fonts.metrics(cmd.font_family, cmd.font_size, cmd.font_weight, cmd.font_italic);
    float pen_x = cmd.rect.x;
    float baseline = cmd.rect.y + (cmd.rect.h - (fm.ascent + fm.descent)) * 0.5f + fm.ascent;
    float op = cmd.opacity * (static_cast<float>(cmd.color.a) / 255.0f);
    if (op <= 0.0f) return;

    utf8::decode(cmd.text.data(), cmd.text.size(), [&](uint32_t cp) {
        if (cp == utf8::kInvalid) cp = utf8::kReplacement;
        const GlyphBitmap& g = fonts.glyph(cp, cmd.font_family, cmd.font_size, cmd.font_weight, cmd.font_italic);
        int gx = static_cast<int>(std::round(pen_x)) + g.bearing_x;
        int gy = static_cast<int>(std::round(baseline)) - g.bearing_y;

        for (int row = 0; row < g.height; ++row) {
            int dy = gy + row;
            if (dy < clip.y0 || dy >= clip.y1) continue;
            for (int col = 0; col < g.width; ++col) {
                int dx = gx + col;
                if (dx < clip.x0 || dx >= clip.x1) continue;
                uint8_t cov = g.alpha[static_cast<size_t>(row) * g.width + col];
                if (!cov) continue;
                uint8_t sa = clamp_u8(static_cast<float>(cov) * op);
                blend_px(fb + (static_cast<size_t>(dy) * w + dx) * 4, cmd.color.r, cmd.color.g, cmd.color.b, sa);
            }
        }
        pen_x += g.advance;
    });

    if (cmd.underline)
        draw_fill_rect(fb, w, clip, {cmd.rect.x, baseline + 2.0f, pen_x - cmd.rect.x, 1.0f}, cmd.color, 0, cmd.opacity);
    if (cmd.line_through)
        draw_fill_rect(fb, w, clip, {cmd.rect.x, baseline - fm.ascent * 0.35f, pen_x - cmd.rect.x, 1.0f}, cmd.color, 0, cmd.opacity);
}

void draw_image(uint8_t* fb, int w, const IClip& clip, const DrawCmd& cmd) {
    if (!cmd.image || !cmd.image->valid() || cmd.rect.empty()) return;
    const Image& img = *cmd.image;
    Rect dst_r = cmd.rect;
    float u0 = 0.0f, v0 = 0.0f, u1 = 1.0f, v1 = 1.0f;
    float src_ar = static_cast<float>(img.width) / static_cast<float>(std::max(1, img.height));
    float dst_ar = dst_r.w / std::max(0.001f, dst_r.h);
    if (cmd.object_fit == ObjectFit::Cover) {
        if (src_ar > dst_ar) {
            float keep = dst_ar / src_ar;
            u0 = (1.0f - keep) * 0.5f;
            u1 = 1.0f - u0;
        } else {
            float keep = src_ar / dst_ar;
            v0 = (1.0f - keep) * 0.5f;
            v1 = 1.0f - v0;
        }
    } else if (cmd.object_fit == ObjectFit::Contain) {
        if (src_ar > dst_ar) {
            float nh = dst_r.w / src_ar;
            dst_r.y += (dst_r.h - nh) * 0.5f;
            dst_r.h = nh;
        } else {
            float nw = dst_r.h * src_ar;
            dst_r.x += (dst_r.w - nw) * 0.5f;
            dst_r.w = nw;
        }
    }

    int x0 = std::max(clip.x0, static_cast<int>(std::floor(dst_r.x)));
    int y0 = std::max(clip.y0, static_cast<int>(std::floor(dst_r.y)));
    int x1 = std::min(clip.x1, static_cast<int>(std::ceil(dst_r.x + dst_r.w)));
    int y1 = std::min(clip.y1, static_cast<int>(std::ceil(dst_r.y + dst_r.h)));
    if (x0 >= x1 || y0 >= y1) return;

    float rad = std::clamp(cmd.radius, 0.0f, std::min(dst_r.w, dst_r.h) * 0.5f);
    float cx = dst_r.x + dst_r.w * 0.5f, cy = dst_r.y + dst_r.h * 0.5f;
    float hx = dst_r.w * 0.5f, hy = dst_r.h * 0.5f;

    for (int y = y0; y < y1; ++y) {
        float tv = (static_cast<float>(y) + 0.5f - dst_r.y) / dst_r.h;
        float v = v0 + tv * (v1 - v0);
        int sy = std::clamp(static_cast<int>(v * img.height), 0, img.height - 1);
        float py = (static_cast<float>(y) + 0.5f) - cy;
        uint8_t* dst = fb + (static_cast<size_t>(y) * w + x0) * 4;
        for (int x = x0; x < x1; ++x, dst += 4) {
            float cov = 1.0f;
            if (rad >= 0.5f) {
                float d = sd_rounded_box((static_cast<float>(x) + 0.5f) - cx, py, hx, hy, rad);
                if (d >= 0.5f) continue;
                if (d > -0.5f) cov = 0.5f - d;
            }
            float tu = (static_cast<float>(x) + 0.5f - dst_r.x) / dst_r.w;
            float u = u0 + tu * (u1 - u0);
            int sx = std::clamp(static_cast<int>(u * img.width), 0, img.width - 1);
            const uint8_t* s = img.rgba.data() + (static_cast<size_t>(sy) * img.width + sx) * 4;
            blend_px(dst, s[0], s[1], s[2], clamp_u8(static_cast<float>(s[3]) * cmd.opacity * cov));
        }
    }
}

} // namespace

void SoftwareRenderer::resize(int width, int height) {
    _w = std::max(1, width);
    _h = std::max(1, height);
    _fb.assign(static_cast<size_t>(_w) * _h * 4, 255);
}

void SoftwareRenderer::render(const DisplayList& dl, FontEngine& fonts) {
    if (_w <= 0 || _h <= 0) return;

    // Clear framebuffer
    for (size_t i = 0, n = static_cast<size_t>(_w) * _h; i < n; ++i) {
        _fb[i * 4 + 0] = dl.clear_color.r;
        _fb[i * 4 + 1] = dl.clear_color.g;
        _fb[i * 4 + 2] = dl.clear_color.b;
        _fb[i * 4 + 3] = 255;
    }

    std::vector<IClip> clips;
    clips.push_back({0, 0, _w, _h});

    for (const auto& cmd : dl.cmds) {
        const IClip& c = clips.back();
        switch (cmd.op) {
        case DrawOp::PushClip: {
            IClip nc{static_cast<int>(std::floor(cmd.rect.x)),
                     static_cast<int>(std::floor(cmd.rect.y)),
                     static_cast<int>(std::ceil(cmd.rect.x + cmd.rect.w)),
                     static_cast<int>(std::ceil(cmd.rect.y + cmd.rect.h))};
            clips.push_back(c.intersect(nc));
            break;
        }
        case DrawOp::PopClip:
            if (clips.size() > 1) clips.pop_back();
            break;
        case DrawOp::ShadowRect:
            if (!c.empty()) draw_shadow_rect(_fb.data(), _w, c, cmd);
            break;
        case DrawOp::FillRect:
            if (!c.empty()) draw_fill_rect(_fb.data(), _w, c, cmd.rect, cmd.color, cmd.radius, cmd.opacity);
            break;
        case DrawOp::BorderRect:
            if (!c.empty()) draw_border_rect(_fb.data(), _w, c, cmd);
            break;
        case DrawOp::Text:
            if (!c.empty()) draw_text(_fb.data(), _w, c, cmd, fonts);
            break;
        case DrawOp::Image:
            if (!c.empty()) draw_image(_fb.data(), _w, c, cmd);
            break;
        }
    }
}

} // namespace brwsr
