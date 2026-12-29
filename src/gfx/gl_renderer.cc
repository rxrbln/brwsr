// GPU-accelerated OpenGL 2D compositor/renderer (batched vertex arrays + tiled GPU scroll)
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

struct GlVert {
    float   x, y, u, v;
    uint8_t r, g, b, a;
};

struct GlBatch {
    std::vector<GlVert> verts;
    GLuint cur_tex = 0;

    void set_tex(GLuint tex) {
        if (cur_tex != tex) {
            flush();
            cur_tex = tex;
        }
    }

    void flush() {
        if (verts.empty()) return;

        glEnableClientState(GL_VERTEX_ARRAY);
        glEnableClientState(GL_COLOR_ARRAY);
        glVertexPointer(2, GL_FLOAT, static_cast<GLsizei>(sizeof(GlVert)), &verts[0].x);
        glColorPointer(4, GL_UNSIGNED_BYTE, static_cast<GLsizei>(sizeof(GlVert)), &verts[0].r);

        if (cur_tex != 0) {
            glEnable(GL_TEXTURE_2D);
            glBindTexture(GL_TEXTURE_2D, cur_tex);
            glEnableClientState(GL_TEXTURE_COORD_ARRAY);
            glTexCoordPointer(2, GL_FLOAT, static_cast<GLsizei>(sizeof(GlVert)), &verts[0].u);
        } else {
            glDisable(GL_TEXTURE_2D);
            glDisableClientState(GL_TEXTURE_COORD_ARRAY);
        }

        glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(verts.size()));
        verts.clear();
    }

    void push_tri(float x0, float y0, float u0, float v0,
                  float x1, float y1, float u1, float v1,
                  float x2, float y2, float u2, float v2,
                  uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
        verts.push_back({x0, y0, u0, v0, r, g, b, a});
        verts.push_back({x1, y1, u1, v1, r, g, b, a});
        verts.push_back({x2, y2, u2, v2, r, g, b, a});
    }

    void push_quad(float x0, float y0, float x1, float y1,
                   float u0, float v0, float u1, float v1,
                   uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
        verts.push_back({x0, y0, u0, v0, r, g, b, a});
        verts.push_back({x1, y0, u1, v0, r, g, b, a});
        verts.push_back({x1, y1, u1, v1, r, g, b, a});
        verts.push_back({x0, y0, u0, v0, r, g, b, a});
        verts.push_back({x1, y1, u1, v1, r, g, b, a});
        verts.push_back({x0, y1, u0, v1, r, g, b, a});
    }

    void push_rounded_rect(Rect r, float radius, uint8_t cr, uint8_t cg, uint8_t cb, uint8_t ca) {
        if (r.empty() || ca == 0) return;
        set_tex(0);

        float rad = std::clamp(radius, 0.0f, std::min(r.w, r.h) * 0.5f);
        if (rad < 0.75f) {
            push_quad(r.x, r.y, r.x + r.w, r.y + r.h, 0.0f, 0.0f, 0.0f, 0.0f, cr, cg, cb, ca);
            return;
        }

        constexpr int kSegs = 6;
        struct Corner { float cx, cy, a0; };
        Corner cs[4] = {
            {r.x + r.w - rad, r.y + rad,       -kPi * 0.5f},
            {r.x + r.w - rad, r.y + r.h - rad,  0.0f},
            {r.x + rad,       r.y + r.h - rad,  kPi * 0.5f},
            {r.x + rad,       r.y + rad,        kPi},
        };

        float mx = r.x + r.w * 0.5f;
        float my = r.y + r.h * 0.5f;
        float first_x = 0.0f, first_y = 0.0f;
        float prev_x = 0.0f, prev_y = 0.0f;
        bool has_prev = false;

        for (int c = 0; c < 4; ++c) {
            for (int s = 0; s <= kSegs; ++s) {
                float a = cs[c].a0 + (kPi * 0.5f) * (static_cast<float>(s) / kSegs);
                float px = cs[c].cx + std::cos(a) * rad;
                float py = cs[c].cy + std::sin(a) * rad;
                if (!has_prev) {
                    first_x = px;
                    first_y = py;
                    has_prev = true;
                } else {
                    push_tri(mx, my, 0.0f, 0.0f, prev_x, prev_y, 0.0f, 0.0f, px, py, 0.0f, 0.0f, cr, cg, cb, ca);
                }
                prev_x = px;
                prev_y = py;
            }
        }
        push_tri(mx, my, 0.0f, 0.0f, prev_x, prev_y, 0.0f, 0.0f, first_x, first_y, 0.0f, 0.0f, cr, cg, cb, ca);
    }

    void push_rounded_border(Rect r, float radius, float bw, uint8_t cr, uint8_t cg, uint8_t cb, uint8_t ca) {
        if (r.empty() || bw <= 0.0f || ca == 0) return;
        set_tex(0);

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

        float f_ox = 0.0f, f_oy = 0.0f, f_ix = 0.0f, f_iy = 0.0f;
        float p_ox = 0.0f, p_oy = 0.0f, p_ix = 0.0f, p_iy = 0.0f;
        bool has_prev = false;

        auto emit_seg = [&](float ox, float oy, float ix, float iy) {
            if (!has_prev) {
                f_ox = ox; f_oy = oy; f_ix = ix; f_iy = iy;
                has_prev = true;
            } else {
                push_tri(p_ox, p_oy, 0.0f, 0.0f, p_ix, p_iy, 0.0f, 0.0f, ix, iy, 0.0f, 0.0f, cr, cg, cb, ca);
                push_tri(p_ox, p_oy, 0.0f, 0.0f, ix, iy, 0.0f, 0.0f, ox, oy, 0.0f, 0.0f, cr, cg, cb, ca);
            }
            p_ox = ox; p_oy = oy; p_ix = ix; p_iy = iy;
        };

        for (int c = 0; c < 4; ++c) {
            for (int s = 0; s <= kSegs; ++s) {
                float a = cs[c].a0 + (kPi * 0.5f) * (static_cast<float>(s) / kSegs);
                float ca_ = std::cos(a);
                float sa_ = std::sin(a);
                emit_seg(cs[c].ox + ca_ * rad, cs[c].oy + sa_ * rad,
                         cs[c].ix + ca_ * irad, cs[c].iy + sa_ * irad);
            }
        }
        emit_seg(f_ox, f_oy, f_ix, f_iy);
    }
};

} // namespace

struct GlRenderer::Impl {
    bool   ready = false;
    GLuint atlas_tex = 0;
    std::vector<uint8_t> atlas_rgba;
    int    pen_x = 1, pen_y = 1, row_h = 0;
    bool   atlas_dirty = false;
    std::unordered_map<uint64_t, AtlasEntry> glyphs;
    GlBatch batch;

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
            if (pen_y + g.height + 1 >= kAtlasSize) {
                batch.flush();
                reset_atlas();
            }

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

    std::unordered_map<const Image*, GLuint> inverted_tex;

    GLuint ensure_image_tex(Image& img, bool invert = false) {
        if (invert) {
            auto it = inverted_tex.find(&img);
            if (it != inverted_tex.end()) return it->second;
            std::vector<uint8_t> inv(img.rgba.size());
            for (size_t i = 0; i + 3 < img.rgba.size(); i += 4) {
                inv[i + 0] = static_cast<uint8_t>(255u - img.rgba[i + 0]);
                inv[i + 1] = static_cast<uint8_t>(255u - img.rgba[i + 1]);
                inv[i + 2] = static_cast<uint8_t>(255u - img.rgba[i + 2]);
                inv[i + 3] = img.rgba[i + 3];
            }
            GLuint id = 0;
            glGenTextures(1, &id);
            glBindTexture(GL_TEXTURE_2D, id);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, img.width, img.height, 0,
                         GL_RGBA, GL_UNSIGNED_BYTE, inv.data());
            inverted_tex[&img] = id;
            return id;
        }
        if (img.gl_tex_id != 0) return img.gl_tex_id;
        GLuint id = 0;
        glGenTextures(1, &id);
        glBindTexture(GL_TEXTURE_2D, id);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, img.width, img.height, 0,
                     GL_RGBA, GL_UNSIGNED_BYTE, img.rgba.data());
        img.gl_tex_id = id;
        return id;
    }

    void begin_frame(Color clear_color, int vw, int vh) {
        glViewport(0, 0, vw, vh);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_CULL_FACE);
        glDisable(GL_LIGHTING);
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

        glClearColor(clear_color.r / 255.0f, clear_color.g / 255.0f, clear_color.b / 255.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);

        glMatrixMode(GL_PROJECTION);
        glLoadIdentity();
        glOrtho(0.0, static_cast<double>(vw), static_cast<double>(vh), 0.0, -1.0, 1.0);
        glMatrixMode(GL_MODELVIEW);
        glLoadIdentity();

        batch.verts.clear();
        batch.cur_tex = 0;
    }

    void end_frame() {
        batch.flush();
        glDisableClientState(GL_VERTEX_ARRAY);
        glDisableClientState(GL_COLOR_ARRAY);
        glDisableClientState(GL_TEXTURE_COORD_ARRAY);
        glDisable(GL_TEXTURE_2D);
        glDisable(GL_SCISSOR_TEST);
        batch.cur_tex = 0;
    }

    void apply_scissor(const Rect& c, int vw, int vh) {
        batch.flush();
        if (c.x <= 0.0f && c.y <= 0.0f &&
            c.x + c.w >= static_cast<float>(vw) &&
            c.y + c.h >= static_cast<float>(vh)) {
            glDisable(GL_SCISSOR_TEST);
        } else {
            glEnable(GL_SCISSOR_TEST);
            int sx0 = std::clamp(static_cast<int>(std::floor(c.x)), 0, vw);
            int sy0 = std::clamp(static_cast<int>(std::floor(c.y)), 0, vh);
            int sx1 = std::clamp(static_cast<int>(std::ceil(c.x + c.w)), 0, vw);
            int sy1 = std::clamp(static_cast<int>(std::ceil(c.y + c.h)), 0, vh);
            int sw = std::max(0, sx1 - sx0);
            int sh = std::max(0, sy1 - sy0);
            int gl_y = std::max(0, vh - sy1);
            glScissor(sx0, gl_y, sw, sh);
        }
    }

    void render_cmds(const std::vector<DrawCmd>& cmds, FontEngine& fonts,
                     float shift_y, Rect initial_clip, int vw, int vh) {
        if (cmds.empty() || initial_clip.empty()) return;

        // Pre-populate glyph atlas ONLY for visible Text commands intersecting initial_clip +- 48px
        const float pre_y0 = initial_clip.y - 48.0f;
        const float pre_y1 = initial_clip.y + initial_clip.h + 48.0f;
        for (const auto& cmd : cmds) {
            if (cmd.op != DrawOp::Text) continue;
            float cy0 = cmd.rect.y + shift_y;
            float cy1 = cy0 + cmd.rect.h;
            if (cy1 < pre_y0 || cy0 > pre_y1) continue;
            utf8::decode(cmd.text.data(), cmd.text.size(), [&](uint32_t cp) {
                if (cp == utf8::kInvalid) cp = utf8::kReplacement;
                get_glyph(fonts, cp, cmd.font_family, cmd.font_size, cmd.font_weight, cmd.font_italic);
            });
        }
        flush_atlas();

        std::vector<Rect> clips;
        clips.push_back(initial_clip);
        apply_scissor(clips.back(), vw, vh);

        for (const auto& cmd : cmds) {
            switch (cmd.op) {
            case DrawOp::PushClip: {
                Rect shifted{cmd.rect.x, cmd.rect.y + shift_y, cmd.rect.w, cmd.rect.h};
                const Rect& p = clips.back();
                float x0 = std::max(p.x, shifted.x);
                float y0 = std::max(p.y, shifted.y);
                float x1 = std::min(p.x + p.w, shifted.x + shifted.w);
                float y1 = std::min(p.y + p.h, shifted.y + shifted.h);
                clips.push_back({x0, y0, std::max(0.0f, x1 - x0), std::max(0.0f, y1 - y0)});
                apply_scissor(clips.back(), vw, vh);
                break;
            }
            case DrawOp::PopClip:
                if (clips.size() > 1) {
                    clips.pop_back();
                    apply_scissor(clips.back(), vw, vh);
                }
                break;
            case DrawOp::ShadowRect: {
                const Rect& clip = clips.back();
                if (clip.empty()) break;
                Rect r{cmd.rect.x, cmd.rect.y + shift_y, cmd.rect.w, cmd.rect.h};
                float blur = std::max(2.0f, cmd.blur);
                if (r.y + r.h + blur <= clip.y || r.y - blur >= clip.y + clip.h) break;
                for (int step = 3; step >= 1; --step) {
                    float grow = blur * (static_cast<float>(step) / 3.0f);
                    Rect sr{r.x - grow, r.y - grow, r.w + grow * 2.0f, r.h + grow * 2.0f};
                    uint8_t a = clamp_u8(static_cast<float>(cmd.color.a) * cmd.opacity *
                                         (0.28f / static_cast<float>(step)));
                    batch.push_rounded_rect(sr, cmd.radius + grow * 0.5f,
                                            cmd.color.r, cmd.color.g, cmd.color.b, a);
                }
                break;
            }
            case DrawOp::FillRect: {
                const Rect& clip = clips.back();
                if (clip.empty()) break;
                Rect r{cmd.rect.x, cmd.rect.y + shift_y, cmd.rect.w, cmd.rect.h};
                if (r.y + r.h <= clip.y || r.y >= clip.y + clip.h) break;
                uint8_t a = clamp_u8(static_cast<float>(cmd.color.a) * cmd.opacity);
                batch.push_rounded_rect(r, cmd.radius, cmd.color.r, cmd.color.g, cmd.color.b, a);
                break;
            }
            case DrawOp::BorderRect: {
                const Rect& clip = clips.back();
                if (clip.empty()) break;
                Rect r{cmd.rect.x, cmd.rect.y + shift_y, cmd.rect.w, cmd.rect.h};
                if (r.y + r.h <= clip.y || r.y >= clip.y + clip.h) break;
                float bw = std::max({cmd.bt, cmd.br, cmd.bb, cmd.bl});
                if (cmd.radius >= 0.75f && bw > 0.0f) {
                    Color bc = !cmd.ct.transparent() ? cmd.ct : cmd.cl;
                    uint8_t a = clamp_u8(static_cast<float>(bc.a) * cmd.opacity);
                    batch.push_rounded_border(r, cmd.radius, bw, bc.r, bc.g, bc.b, a);
                } else {
                    if (cmd.bt > 0.0f) {
                        uint8_t a = clamp_u8(static_cast<float>(cmd.ct.a) * cmd.opacity);
                        batch.push_rounded_rect({r.x, r.y, r.w, cmd.bt}, 0.0f,
                                                cmd.ct.r, cmd.ct.g, cmd.ct.b, a);
                    }
                    if (cmd.bb > 0.0f) {
                        uint8_t a = clamp_u8(static_cast<float>(cmd.cb.a) * cmd.opacity);
                        batch.push_rounded_rect({r.x, r.y + r.h - cmd.bb, r.w, cmd.bb}, 0.0f,
                                                cmd.cb.r, cmd.cb.g, cmd.cb.b, a);
                    }
                    if (cmd.bl > 0.0f) {
                        uint8_t a = clamp_u8(static_cast<float>(cmd.cl.a) * cmd.opacity);
                        batch.push_rounded_rect({r.x, r.y, cmd.bl, r.h}, 0.0f,
                                                cmd.cl.r, cmd.cl.g, cmd.cl.b, a);
                    }
                    if (cmd.br > 0.0f) {
                        uint8_t a = clamp_u8(static_cast<float>(cmd.cr.a) * cmd.opacity);
                        batch.push_rounded_rect({r.x + r.w - cmd.br, r.y, cmd.br, r.h}, 0.0f,
                                                cmd.cr.r, cmd.cr.g, cmd.cr.b, a);
                    }
                }
                break;
            }
            case DrawOp::Text: {
                const Rect& clip = clips.back();
                if (clip.empty()) break;
                Rect r{cmd.rect.x, cmd.rect.y + shift_y, cmd.rect.w, cmd.rect.h};
                if (r.y + r.h + 4.0f <= clip.y || r.y - 4.0f >= clip.y + clip.h) break;
                FontMetrics fm = fonts.metrics(cmd.font_family, cmd.font_size, cmd.font_weight, cmd.font_italic);
                float pen_x = r.x;
                float baseline = r.y + (r.h - (fm.ascent + fm.descent)) * 0.5f + fm.ascent;
                uint8_t a = clamp_u8(static_cast<float>(cmd.color.a) * cmd.opacity);

                batch.set_tex(atlas_tex);
                utf8::decode(cmd.text.data(), cmd.text.size(), [&](uint32_t cp) {
                    if (cp == utf8::kInvalid) cp = utf8::kReplacement;
                    const AtlasEntry& e = get_glyph(fonts, cp, cmd.font_family, cmd.font_size,
                                                    cmd.font_weight, cmd.font_italic);
                    if (atlas_dirty) {
                        batch.flush();
                        flush_atlas();
                    }
                    if (e.w > 0 && e.h > 0) {
                        float gx = std::round(pen_x) + static_cast<float>(e.bx);
                        float gy = std::round(baseline) - static_cast<float>(e.by);
                        batch.push_quad(gx, gy, gx + static_cast<float>(e.w), gy + static_cast<float>(e.h),
                                        e.u0, e.v0, e.u1, e.v1,
                                        cmd.color.r, cmd.color.g, cmd.color.b, a);
                    }
                    pen_x += e.adv + cmd.letter_spacing;
                });

                if (cmd.underline) {
                    batch.push_rounded_rect({r.x, baseline + 2.0f, pen_x - r.x, 1.0f}, 0.0f,
                                            cmd.color.r, cmd.color.g, cmd.color.b, a);
                }
                if (cmd.line_through) {
                    batch.push_rounded_rect({r.x, baseline - fm.ascent * 0.35f, pen_x - r.x, 1.0f}, 0.0f,
                                            cmd.color.r, cmd.color.g, cmd.color.b, a);
                }
                break;
            }
            case DrawOp::Image: {
                const Rect& clip = clips.back();
                if (clip.empty()) break;
                Rect r{cmd.rect.x, cmd.rect.y + shift_y, cmd.rect.w, cmd.rect.h};
                if (r.y + r.h <= clip.y || r.y >= clip.y + clip.h) break;
                if (!cmd.image || !cmd.image->valid()) break;
                GLuint tex = ensure_image_tex(*cmd.image, cmd.filter_invert);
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
                uint8_t a = clamp_u8(255.0f * cmd.opacity);
                batch.set_tex(tex);
                batch.push_quad(r.x, r.y, r.x + r.w, r.y + r.h, u0, v0, u1, v1, 255, 255, 255, a);
                break;
            }
            }
        }
        batch.flush();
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
    _impl->batch.verts.reserve(4096);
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
    if (vw <= 0 || vh <= 0) return;
    if (!_impl->ready && !init()) return;

    _impl->begin_frame(dl.clear_color, vw, vh);
    const Rect full_clip{0.0f, 0.0f, static_cast<float>(vw), static_cast<float>(vh)};
    _impl->render_cmds(dl.cmds, fonts, 0.0f, full_clip, vw, vh);
    for (const auto& sl : dl.sticky_layers) {
        Rect sclip = full_clip;
        if (sl.has_clip) {
            float x0 = std::max(sclip.x, sl.clip_rect.x);
            float y0 = std::max(sclip.y, sl.clip_rect.y);
            float x1 = std::min(sclip.x + sclip.w, sl.clip_rect.x + sl.clip_rect.w);
            float y1 = std::min(sclip.y + sclip.h, sl.clip_rect.y + sl.clip_rect.h);
            sclip = {x0, y0, std::max(0.0f, x1 - x0), std::max(0.0f, y1 - y0)};
            if (sclip.empty()) continue;
        }
        float clamped_y = std::clamp(sl.sticky_top, sl.min_y, sl.max_y);
        _impl->render_cmds(sl.cmds, fonts, clamped_y - sl.orig_y, sclip, vw, vh);
    }
    _impl->render_cmds(dl.fixed_cmds, fonts, 0.0f, full_clip, vw, vh);
    _impl->render_cmds(dl.chrome_cmds, fonts, 0.0f, full_clip, vw, vh);
    _impl->end_frame();
#else
    (void)dl; (void)fonts; (void)vw; (void)vh;
#endif
}

void GlRenderer::render_tiled(TileCache& cache, const DisplayList& dl, FontEngine& fonts,
                              float scroll_y, float chrome_y, int scroll_dir,
                              int vw, int vh) {
    ViewTransform vt;
    vt.scroll_y = scroll_y;
    vt.chrome_y = chrome_y;
    vt.scroll_dir = scroll_dir;
    vt.layout_w = static_cast<float>(vw);
    render_tiled(cache, dl, fonts, vt, vw, vh);
}

void GlRenderer::render_tiled(TileCache& cache, const DisplayList& dl, FontEngine& fonts,
                              const ViewTransform& vt, int vw, int vh) {
#ifdef BRWSR_HAS_GL
    if (vw <= 0 || vh <= 0) return;
    if (!_impl->ready && !init()) return;

    // 1. Reclaim retired tile GL textures from eviction/invalidation
    std::vector<uint32_t> retired;
    cache.take_retired_gl_textures(retired);
    for (uint32_t id : retired) {
        if (id != 0) {
            GLuint tid = static_cast<GLuint>(id);
            glDeleteTextures(1, &tid);
        }
    }

    // 2. Prepare visible + overscan tiles at steady tile_scale (zero re-rasterization during active pinch!)
    const float zoom = std::clamp(vt.zoom, 0.2f, 6.0f);
    const float tscale = std::clamp(vt.tile_scale, 0.2f, 4.0f);
    const float layout_w = (vt.layout_w > 0.0f) ? vt.layout_w : static_cast<float>(vw);
    const int tile_w = std::max(1, static_cast<int>(std::ceil(layout_w * tscale)));
    const float page_h = std::max(1.0f, static_cast<float>(vh) - vt.chrome_y);
    const float vis_css_h = page_h / zoom;
    const int overscan_budget = (std::fabs(zoom - tscale) > 0.01f) ? 0 : 1;
    cache.prepare(dl, fonts, tile_w, vt.scroll_y, vis_css_h, vt.scroll_dir, overscan_budget, tscale);

    // 3. Frame setup (ortho, blend, clear)
    _impl->begin_frame(dl.clear_color, vw, vh);

    // 4. Clip page area and composite hardware-scaled tiles with sub-pixel precision
    const Rect page_clip{0.0f, vt.chrome_y, static_cast<float>(vw), page_h};
    _impl->apply_scissor(page_clip, vw, vh);

    const float css_y0 = vt.scroll_y - std::max(0.0f, vt.overscroll_y) / zoom;
    const float css_y1 = vt.scroll_y + (page_h - std::min(0.0f, vt.overscroll_y)) / zoom;
    const int first_tile = std::max(0, static_cast<int>(std::floor(css_y0 * tscale / static_cast<float>(TileCache::kTileHeight))));
    const int last_tile = std::max(first_tile, static_cast<int>(std::floor(css_y1 * tscale / static_cast<float>(TileCache::kTileHeight))));
    const float draw_scale = zoom / tscale;
    const float tx0 = vt.overscroll_x - vt.scroll_x * zoom;

    for (int t = first_tile; t <= last_tile; ++t) {
        SurfaceTile* tile = cache.find_tile(t, dl.generation, tile_w, tscale);
        if (!tile || tile->rgba.empty() || tile->width <= 0 || tile->height <= 0) continue;

        float doc_y_css = static_cast<float>(t * TileCache::kTileHeight) / tscale;
        float ty = vt.chrome_y + vt.overscroll_y + (doc_y_css - vt.scroll_y) * zoom;
        float tw = static_cast<float>(tile->width) * draw_scale;
        float th = static_cast<float>(tile->height) * draw_scale;
        if (ty + th <= vt.chrome_y || ty >= vt.chrome_y + page_h) continue;

        if (tile->gl_tex_id == 0) {
            GLuint tid = 0;
            glGenTextures(1, &tid);
            glBindTexture(GL_TEXTURE_2D, tid);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, tile->width, tile->height, 0,
                         GL_RGBA, GL_UNSIGNED_BYTE, tile->rgba.data());
            tile->gl_tex_id = static_cast<uint32_t>(tid);
            tile->gl_tex_w = tile->width;
            tile->gl_tex_h = tile->height;
            tile->gl_dirty = false;
        } else if (tile->gl_dirty) {
            glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(tile->gl_tex_id));
            if (tile->gl_tex_w == tile->width && tile->gl_tex_h == tile->height) {
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, tile->width, tile->height,
                                GL_RGBA, GL_UNSIGNED_BYTE, tile->rgba.data());
            } else {
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, tile->width, tile->height, 0,
                             GL_RGBA, GL_UNSIGNED_BYTE, tile->rgba.data());
                tile->gl_tex_w = tile->width;
                tile->gl_tex_h = tile->height;
            }
            tile->gl_dirty = false;
        }

        _impl->batch.set_tex(static_cast<GLuint>(tile->gl_tex_id));
        _impl->batch.push_quad(tx0, ty, tx0 + tw, ty + th,
                               0.0f, 0.0f, 1.0f, 1.0f,
                               255, 255, 255, 255);
    }
    _impl->batch.flush();

    // 5. Render position:sticky and position:fixed overlays scaled & shifted by visual viewport
    if (std::fabs(zoom - 1.0f) > 1e-3f || std::fabs(vt.scroll_x) > 0.25f ||
        std::fabs(vt.overscroll_x) > 0.25f || std::fabs(vt.overscroll_y) > 0.25f) {
        glMatrixMode(GL_MODELVIEW);
        glPushMatrix();
        glTranslatef(vt.overscroll_x - vt.scroll_x * zoom, vt.chrome_y + vt.overscroll_y, 0.0f);
        glScalef(zoom, zoom, 1.0f);
        for (const auto& sl : dl.sticky_layers) {
            float clamped_y = std::clamp(vt.scroll_y + sl.sticky_top, sl.min_y, sl.max_y);
            _impl->render_cmds(sl.cmds, fonts, clamped_y - sl.orig_y - vt.scroll_y,
                               {0.0f, 0.0f, layout_w, vis_css_h + 100.0f}, vw, vh);
        }
        _impl->render_cmds(dl.fixed_cmds, fonts, 0.0f,
                           {0.0f, 0.0f, layout_w, vis_css_h + 100.0f}, vw, vh);
        _impl->batch.flush();
        glPopMatrix();
    } else {
        for (const auto& sl : dl.sticky_layers) {
            Rect sclip = page_clip;
            if (sl.has_clip) {
                float sx0 = sl.clip_rect.x;
                float sy0 = vt.chrome_y + sl.clip_rect.y - vt.scroll_y;
                float x0 = std::max(sclip.x, sx0);
                float y0 = std::max(sclip.y, sy0);
                float x1 = std::min(sclip.x + sclip.w, sx0 + sl.clip_rect.w);
                float y1 = std::min(sclip.y + sclip.h, sy0 + sl.clip_rect.h);
                sclip = {x0, y0, std::max(0.0f, x1 - x0), std::max(0.0f, y1 - y0)};
                if (sclip.empty()) continue;
            }
            float clamped_y = std::clamp(vt.scroll_y + sl.sticky_top, sl.min_y, sl.max_y);
            _impl->render_cmds(sl.cmds, fonts, vt.chrome_y + clamped_y - sl.orig_y - vt.scroll_y, sclip, vw, vh);
        }
        _impl->render_cmds(dl.fixed_cmds, fonts, vt.chrome_y, page_clip, vw, vh);
    }

    // 6. Render browser chrome shifted by 0 clipped to full viewport
    const Rect full_clip{0.0f, 0.0f, static_cast<float>(vw), static_cast<float>(vh)};
    _impl->render_cmds(dl.chrome_cmds, fonts, 0.0f, full_clip, vw, vh);

    _impl->end_frame();
#else
    (void)cache; (void)dl; (void)fonts;
    (void)vt; (void)vw; (void)vh;
#endif
}

} // namespace brwsr
