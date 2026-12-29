// GPU-accelerated OpenGL 2D compositor/renderer (glyph atlas + batched geometry)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/gl_renderer.h"
#include "abi/utf8.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <unordered_map>
#include <vector>

#ifdef BRWSR_HAS_GL
#include <GL/gl.h>
#endif

namespace brwsr {

#ifdef BRWSR_HAS_GL

namespace {

constexpr int kAtlasSize = 1024;
constexpr float kPi = 3.14159265358979323846f;

struct AtlasEntry {
    int   w = 0, h = 0;
    int   bx = 0, by = 0;
    float adv = 0.0f;
    float u0 = 0, v0 = 0, u1 = 0, v1 = 0;
};

uint64_t atlas_key(uint32_t cp, FontFamily fam, int px, bool bold, bool italic) {
    return (static_cast<uint64_t>(cp) << 24) |
           (static_cast<uint64_t>(static_cast<uint8_t>(fam)) << 18) |
           (static_cast<uint64_t>(bold ? 1 : 0) << 17) |
           (static_cast<uint64_t>(italic ? 1 : 0) << 16) |
           static_cast<uint64_t>(px & 0xFFFF);
}

void emit_rounded_rect_fan(Rect r, float radius) {
    float rad = std::clamp(radius, 0.0f, std::min(r.w, r.h) * 0.5f);
    if (rad < 0.75f) {
        glBegin(GL_QUADS);
        glVertex2f(r.x, r.y);
        glVertex2f(r.x + r.w, r.y);
        glVertex2f(r.x + r.w, r.y + r.h);
        glVertex2f(r.x, r.y + r.h);
        glEnd();
        return;
    }

    constexpr int kSegs = 6;
    glBegin(GL_TRIANGLE_FAN);
    glVertex2f(r.x + r.w * 0.5f, r.y + r.h * 0.5f);

    struct Corner { float cx, cy, a0; };
    Corner cs[4] = {
        {r.x + r.w - rad, r.y + rad,       -kPi * 0.5f},
        {r.x + r.w - rad, r.y + r.h - rad,  0.0f},
        {r.x + rad,       r.y + r.h - rad,  kPi * 0.5f},
        {r.x + rad,       r.y + rad,        kPi},
    };
    for (int c = 0; c < 4; ++c) {
        for (int s = 0; s <= kSegs; ++s) {
            float a = cs[c].a0 + (kPi * 0.5f) * (static_cast<float>(s) / kSegs);
            glVertex2f(cs[c].cx + std::cos(a) * rad, cs[c].cy + std::sin(a) * rad);
        }
    }
    glVertex2f(r.x + r.w - rad, r.y); // close fan
    glEnd();
}

void emit_rounded_border(Rect r, float radius, float bw) {
    float rad = std::clamp(radius, 0.0f, std::min(r.w, r.h) * 0.5f);
    float irad = std::max(0.0f, rad - bw);
    Rect ir{r.x + bw, r.y + bw, std::max(0.0f, r.w - 2.0f * bw), std::max(0.0f, r.h - 2.0f * bw)};

    constexpr int kSegs = 6;
    struct Corner { float ox, oy, ix, iy, a0; };
    Corner cs[4] = {
        {r.x + r.w - rad, r.y + rad,       ir.x + ir.w - irad, ir.y + irad,        -kPi * 0.5f},
        {r.x + r.w - rad, r.y + r.h - rad, ir.x + ir.w - irad, ir.y + ir.h - irad,  0.0f},
        {r.x + rad,       r.y + r.h - rad, ir.x + irad,        ir.y + ir.h - irad,  kPi * 0.5f},
        {r.x + rad,       r.y + rad,       ir.x + irad,        ir.y + irad,         kPi},
    };
    glBegin(GL_QUAD_STRIP);
    for (int c = 0; c < 4; ++c) {
        for (int s = 0; s <= kSegs; ++s) {
            float a = cs[c].a0 + (kPi * 0.5f) * (static_cast<float>(s) / kSegs);
            float ca = std::cos(a), sa = std::sin(a);
            glVertex2f(cs[c].ox + ca * rad, cs[c].oy + sa * rad);
            glVertex2f(cs[c].ix + ca * irad, cs[c].iy + sa * irad);
        }
    }
    glVertex2f(r.x + r.w - rad, r.y);
    glVertex2f(ir.x + ir.w - irad, ir.y);
    glEnd();
}

} // namespace

struct GlRenderer::Impl {
    bool   ready = false;
    GLuint atlas_tex = 0;
    std::vector<uint8_t> atlas_rgba;
    int    pen_x = 1, pen_y = 1, row_h = 0;
    bool   atlas_dirty = false;
    std::unordered_map<uint64_t, AtlasEntry> glyphs;

    void reset_atlas() {
        atlas_rgba.assign(static_cast<size_t>(kAtlasSize) * kAtlasSize * 4, 0);
        pen_x = 1; pen_y = 1; row_h = 0;
        glyphs.clear();
        atlas_dirty = true;
    }

    const AtlasEntry& get_glyph(FontEngine& fonts, uint32_t cp, FontFamily fam, float sz, int weight, bool italic) {
        bool bold = weight >= 600;
        int px = std::clamp(static_cast<int>(std::round(sz)), 6, 128);
        uint64_t key = atlas_key(cp, fam, px, bold, italic);
        auto it = glyphs.find(key);
        if (it != glyphs.end()) return it->second;

        const GlyphBitmap& g = fonts.glyph(cp, fam, sz, weight, italic);
        AtlasEntry e;
        e.w = g.width; e.h = g.height;
        e.bx = g.bearing_x; e.by = g.bearing_y;
        e.adv = g.advance;

        if (g.width > 0 && g.height > 0 && g.width < kAtlasSize - 2 && g.height < kAtlasSize - 2) {
            if (pen_x + g.width + 1 >= kAtlasSize) {
                pen_x = 1;
                pen_y += row_h + 1;
                row_h = 0;
            }
            if (pen_y + g.height + 1 >= kAtlasSize) reset_atlas();

            for (int y = 0; y < g.height; ++y) {
                uint8_t* dst = atlas_rgba.data() + (static_cast<size_t>(pen_y + y) * kAtlasSize + pen_x) * 4;
                const uint8_t* src = g.alpha.data() + static_cast<size_t>(y) * g.width;
                for (int x = 0; x < g.width; ++x) {
                    dst[x * 4 + 0] = 255;
                    dst[x * 4 + 1] = 255;
                    dst[x * 4 + 2] = 255;
                    dst[x * 4 + 3] = src[x];
                }
            }
            e.u0 = static_cast<float>(pen_x) / kAtlasSize;
            e.v0 = static_cast<float>(pen_y) / kAtlasSize;
            e.u1 = static_cast<float>(pen_x + g.width) / kAtlasSize;
            e.v1 = static_cast<float>(pen_y + g.height) / kAtlasSize;
            pen_x += g.width + 1;
            row_h = std::max(row_h, g.height);
            atlas_dirty = true;
        }
        return glyphs.emplace(key, e).first->second;
    }

    void flush_atlas() {
        if (!atlas_dirty) return;
        glBindTexture(GL_TEXTURE_2D, atlas_tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, kAtlasSize, kAtlasSize, 0,
                     GL_RGBA, GL_UNSIGNED_BYTE, atlas_rgba.data());
        atlas_dirty = false;
    }

    GLuint ensure_image_tex(Image& img) {
        if (img.gl_tex_id != 0) return img.gl_tex_id;
        GLuint id = 0;
        glGenTextures(1, &id);
        glBindTexture(GL_TEXTURE_2D, id);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, img.width, img.height, 0,
                     GL_RGBA, GL_UNSIGNED_BYTE, img.rgba.data());
        img.gl_tex_id = id;
        return id;
    }
};

#else

struct GlRenderer::Impl {
    bool ready = false;
};

#endif

GlRenderer::GlRenderer() : _impl(std::make_unique<Impl>()) {}
GlRenderer::~GlRenderer() { shutdown(); }

bool GlRenderer::init() {
#ifdef BRWSR_HAS_GL
    if (_impl->ready) return true;
    glGenTextures(1, &_impl->atlas_tex);
    glBindTexture(GL_TEXTURE_2D, _impl->atlas_tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    _impl->reset_atlas();
    _impl->flush_atlas();
    _impl->ready = true;
    return true;
#else
    return false;
#endif
}

void GlRenderer::shutdown() {
#ifdef BRWSR_HAS_GL
    if (_impl->ready && _impl->atlas_tex) {
        glDeleteTextures(1, &_impl->atlas_tex);
        _impl->atlas_tex = 0;
    }
#endif
    _impl->ready = false;
}

void GlRenderer::render(const DisplayList& dl, FontEngine& fonts, int vw, int vh) {
#ifdef BRWSR_HAS_GL
    if (!_impl->ready && !init()) return;

    glViewport(0, 0, vw, vh);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_LIGHTING);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

    glClearColor(dl.clear_color.r / 255.0f, dl.clear_color.g / 255.0f, dl.clear_color.b / 255.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrtho(0.0, static_cast<double>(vw), static_cast<double>(vh), 0.0, -1.0, 1.0);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();

    // Pre-populate glyph atlas before issuing draw commands to minimize texture uploads
    for (const auto& cmd : dl.cmds) {
        if (cmd.op != DrawOp::Text) continue;
        utf8::decode(cmd.text.data(), cmd.text.size(), [&](uint32_t cp) {
            if (cp == utf8::kInvalid) cp = utf8::kReplacement;
            _impl->get_glyph(fonts, cp, cmd.font_family, cmd.font_size, cmd.font_weight, cmd.font_italic);
        });
    }
    _impl->flush_atlas();

    std::vector<Rect> clips;
    clips.push_back({0, 0, static_cast<float>(vw), static_cast<float>(vh)});
    auto apply_scissor = [&]() {
        const Rect& c = clips.back();
        if (clips.size() <= 1) {
            glDisable(GL_SCISSOR_TEST);
        } else {
            glEnable(GL_SCISSOR_TEST);
            int sx = std::max(0, static_cast<int>(std::floor(c.x)));
            int sy = std::max(0, vh - static_cast<int>(std::ceil(c.y + c.h)));
            int sw = std::max(0, static_cast<int>(std::ceil(c.w)));
            int sh = std::max(0, static_cast<int>(std::ceil(c.h)));
            glScissor(sx, sy, sw, sh);
        }
    };

    auto set_color = [](Color c, float op) {
        glColor4ub(c.r, c.g, c.b, clamp_u8(static_cast<float>(c.a) * op));
    };

    for (const auto& cmd : dl.cmds) {
        switch (cmd.op) {
        case DrawOp::PushClip: {
            const Rect& p = clips.back();
            float x0 = std::max(p.x, cmd.rect.x);
            float y0 = std::max(p.y, cmd.rect.y);
            float x1 = std::min(p.x + p.w, cmd.rect.x + cmd.rect.w);
            float y1 = std::min(p.y + p.h, cmd.rect.y + cmd.rect.h);
            clips.push_back({x0, y0, std::max(0.0f, x1 - x0), std::max(0.0f, y1 - y0)});
            apply_scissor();
            break;
        }
        case DrawOp::PopClip:
            if (clips.size() > 1) clips.pop_back();
            apply_scissor();
            break;
        case DrawOp::ShadowRect: {
            glDisable(GL_TEXTURE_2D);
            float blur = std::max(2.0f, cmd.blur);
            for (int step = 3; step >= 1; --step) {
                float grow = blur * (static_cast<float>(step) / 3.0f);
                Rect sr{cmd.rect.x - grow, cmd.rect.y - grow, cmd.rect.w + grow * 2.0f, cmd.rect.h + grow * 2.0f};
                set_color(cmd.color, cmd.opacity * (0.28f / static_cast<float>(step)));
                emit_rounded_rect_fan(sr, cmd.radius + grow * 0.5f);
            }
            break;
        }
        case DrawOp::FillRect:
            glDisable(GL_TEXTURE_2D);
            set_color(cmd.color, cmd.opacity);
            emit_rounded_rect_fan(cmd.rect, cmd.radius);
            break;
        case DrawOp::BorderRect: {
            glDisable(GL_TEXTURE_2D);
            float bw = std::max({cmd.bt, cmd.br, cmd.bb, cmd.bl});
            if (cmd.radius >= 0.75f && bw > 0.0f) {
                set_color(!cmd.ct.transparent() ? cmd.ct : cmd.cl, cmd.opacity);
                emit_rounded_border(cmd.rect, cmd.radius, bw);
            } else {
                const Rect& r = cmd.rect;
                if (cmd.bt > 0) { set_color(cmd.ct, cmd.opacity); emit_rounded_rect_fan({r.x, r.y, r.w, cmd.bt}, 0); }
                if (cmd.bb > 0) { set_color(cmd.cb, cmd.opacity); emit_rounded_rect_fan({r.x, r.y + r.h - cmd.bb, r.w, cmd.bb}, 0); }
                if (cmd.bl > 0) { set_color(cmd.cl, cmd.opacity); emit_rounded_rect_fan({r.x, r.y, cmd.bl, r.h}, 0); }
                if (cmd.br > 0) { set_color(cmd.cr, cmd.opacity); emit_rounded_rect_fan({r.x + r.w - cmd.br, r.y, cmd.br, r.h}, 0); }
            }
            break;
        }
        case DrawOp::Text: {
            FontMetrics fm = fonts.metrics(cmd.font_family, cmd.font_size, cmd.font_weight, cmd.font_italic);
            float pen_x = cmd.rect.x;
            float baseline = cmd.rect.y + (cmd.rect.h - (fm.ascent + fm.descent)) * 0.5f + fm.ascent;

            glEnable(GL_TEXTURE_2D);
            glBindTexture(GL_TEXTURE_2D, _impl->atlas_tex);
            set_color(cmd.color, cmd.opacity);
            glBegin(GL_QUADS);
            utf8::decode(cmd.text.data(), cmd.text.size(), [&](uint32_t cp) {
                if (cp == utf8::kInvalid) cp = utf8::kReplacement;
                const AtlasEntry& e = _impl->get_glyph(fonts, cp, cmd.font_family, cmd.font_size, cmd.font_weight, cmd.font_italic);
                if (e.w > 0 && e.h > 0) {
                    float gx = std::round(pen_x) + static_cast<float>(e.bx);
                    float gy = std::round(baseline) - static_cast<float>(e.by);
                    glTexCoord2f(e.u0, e.v0); glVertex2f(gx, gy);
                    glTexCoord2f(e.u1, e.v0); glVertex2f(gx + e.w, gy);
                    glTexCoord2f(e.u1, e.v1); glVertex2f(gx + e.w, gy + e.h);
                    glTexCoord2f(e.u0, e.v1); glVertex2f(gx, gy + e.h);
                }
                pen_x += e.adv;
            });
            glEnd();

            if (cmd.underline || cmd.line_through) {
                glDisable(GL_TEXTURE_2D);
                if (cmd.underline) emit_rounded_rect_fan({cmd.rect.x, baseline + 2.0f, pen_x - cmd.rect.x, 1.0f}, 0);
                if (cmd.line_through) emit_rounded_rect_fan({cmd.rect.x, baseline - fm.ascent * 0.35f, pen_x - cmd.rect.x, 1.0f}, 0);
            }
            break;
        }
        case DrawOp::Image: {
            if (!cmd.image || !cmd.image->valid()) break;
            GLuint tex = _impl->ensure_image_tex(*cmd.image);
            glEnable(GL_TEXTURE_2D);
            glBindTexture(GL_TEXTURE_2D, tex);
            glColor4ub(255, 255, 255, clamp_u8(255.0f * cmd.opacity));
            Rect r = cmd.rect;
            float u0 = 0.0f, v0 = 0.0f, u1 = 1.0f, v1 = 1.0f;
            float src_ar = static_cast<float>(cmd.image->width) / static_cast<float>(std::max(1, cmd.image->height));
            float dst_ar = r.w / std::max(0.001f, r.h);
            if (cmd.object_fit == ObjectFit::Cover) {
                if (src_ar > dst_ar) {
                    float keep = dst_ar / src_ar;
                    u0 = (1.0f - keep) * 0.5f; u1 = 1.0f - u0;
                } else {
                    float keep = src_ar / dst_ar;
                    v0 = (1.0f - keep) * 0.5f; v1 = 1.0f - v0;
                }
            } else if (cmd.object_fit == ObjectFit::Contain) {
                if (src_ar > dst_ar) {
                    float nh = r.w / src_ar;
                    r.y += (r.h - nh) * 0.5f; r.h = nh;
                } else {
                    float nw = r.h * src_ar;
                    r.x += (r.w - nw) * 0.5f; r.w = nw;
                }
            }
            glBegin(GL_QUADS);
            glTexCoord2f(u0, v0); glVertex2f(r.x, r.y);
            glTexCoord2f(u1, v0); glVertex2f(r.x + r.w, r.y);
            glTexCoord2f(u1, v1); glVertex2f(r.x + r.w, r.y + r.h);
            glTexCoord2f(u0, v1); glVertex2f(r.x, r.y + r.h);
            glEnd();
            break;
        }
        }
    }
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_TEXTURE_2D);
#else
    (void)dl; (void)fonts; (void)vw; (void)vh;
#endif
}

} // namespace brwsr
