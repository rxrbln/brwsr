// GPU-accelerated OpenGL 2D compositor/renderer (batched vertex arrays + tiled GPU scroll)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/gl_renderer.h"
#include "abi/utf8.h"
#include "gfx/display_index.h"
#include "gfx/gl_gpu_accel.h"
#include "gfx/gl_tex_retire.h"
#include "gfx/image_sampler.h"
#include "gfx/layer_ops.h"
#include "gfx/pixel_ops.h"
#include "gfx/shape_math.h"
#include "gfx/svg.h"
#include "gfx/sw_raster.h"
#include "gfx/tile_cache.h"

#include <algorithm>
#include <array>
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
constexpr GLint  kClampToEdge = 0x812F;         // GL_CLAMP_TO_EDGE
constexpr GLint  kLinearMipmapNearest = 0x2701; // GL_LINEAR_MIPMAP_NEAREST
constexpr GLenum kTextureLodBias = 0x8501;      // GL_TEXTURE_LOD_BIAS

struct AtlasEntry {
    int   w = 0, h = 0;
    int   bx = 0, by = 0;
    float adv = 0.0f;
    float u0 = 0, v0 = 0, u1 = 0, v1 = 0;
};

struct AtlasGlyphKey {
    uint64_t font_key = 0;
    uint32_t cp = 0;
    uint16_t px = 0;
    bool operator==(const AtlasGlyphKey& o) const noexcept {
        return cp == o.cp && px == o.px && font_key == o.font_key;
    }
};

struct AtlasGlyphKeyHash {
    size_t operator()(const AtlasGlyphKey& k) const noexcept {
        uint64_t h = k.font_key ^ (static_cast<uint64_t>(k.cp) << 16) ^ k.px;
        h ^= h >> 33;
        h *= 0xFF51AFD7ED558CCDULL;
        h ^= h >> 33;
        return static_cast<size_t>(h);
    }
};

struct GlVert {
    float   x, y, u, v;
    uint8_t r, g, b, a;
};

struct GlBatch {
    std::vector<GlVert> verts;
    GLuint cur_tex = 0;
    bool   has_xform = false;
    float  xform[6] = {1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f};

    void set_transform(const float m[6]) {
        for (int i = 0; i < 6; ++i) xform[i] = m[i];
        has_xform = true;
    }

    void clear_transform() {
        xform[0] = 1.0f; xform[1] = 0.0f;
        xform[2] = 0.0f; xform[3] = 1.0f;
        xform[4] = 0.0f; xform[5] = 0.0f;
        has_xform = false;
    }

    void map_pt(float& x, float& y) const {
        if (!has_xform) return;
        float nx = xform[0] * x + xform[2] * y + xform[4];
        float ny = xform[1] * x + xform[3] * y + xform[5];
        x = nx; y = ny;
    }

    void set_tex(GLuint tex) {
        if (cur_tex != tex) {
            flush();
            cur_tex = tex;
        }
    }

    void flush() {
        if (verts.empty()) return;
        // Textures and blending are premultiplied; callers pass straight colours.
        for (GlVert& v : verts) {
            const uint8_t c[4] = {v.r, v.g, v.b, v.a};
            premultiply_px(c, &v.r);
        }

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
        if (has_xform) {
            map_pt(x0, y0);
            map_pt(x1, y1);
            map_pt(x2, y2);
        }
        verts.push_back({x0, y0, u0, v0, r, g, b, a});
        verts.push_back({x1, y1, u1, v1, r, g, b, a});
        verts.push_back({x2, y2, u2, v2, r, g, b, a});
    }

    void push_quad(float x0, float y0, float x1, float y1,
                   float u0, float v0, float u1, float v1,
                   uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
        if (!has_xform) {
            verts.push_back({x0, y0, u0, v0, r, g, b, a});
            verts.push_back({x1, y0, u1, v0, r, g, b, a});
            verts.push_back({x1, y1, u1, v1, r, g, b, a});
            verts.push_back({x0, y0, u0, v0, r, g, b, a});
            verts.push_back({x1, y1, u1, v1, r, g, b, a});
            verts.push_back({x0, y1, u0, v1, r, g, b, a});
            return;
        }
        float ax0 = x0, ay0 = y0; map_pt(ax0, ay0);
        float ax1 = x1, ay1 = y0; map_pt(ax1, ay1);
        float ax2 = x1, ay2 = y1; map_pt(ax2, ay2);
        float ax3 = x0, ay3 = y1; map_pt(ax3, ay3);
        verts.push_back({ax0, ay0, u0, v0, r, g, b, a});
        verts.push_back({ax1, ay1, u1, v0, r, g, b, a});
        verts.push_back({ax2, ay2, u1, v1, r, g, b, a});
        verts.push_back({ax0, ay0, u0, v0, r, g, b, a});
        verts.push_back({ax2, ay2, u1, v1, r, g, b, a});
        verts.push_back({ax3, ay3, u0, v1, r, g, b, a});
    }

    void push_clip_geo(const ClipGeo& geo, float shift_y,
                       const std::vector<std::pair<float, float>>* pre_tris = nullptr) {
        set_tex(0);
        if (geo.shape == ClipShape::Circle || geo.shape == ClipShape::Ellipse) {
            if (geo.rx <= 0.0f || geo.ry <= 0.0f) return;
            constexpr int kSegs = 32;
            const float cx = geo.cx, cy = geo.cy + shift_y;
            float px = cx + geo.rx, py = cy;
            for (int s = 1; s <= kSegs; ++s) {
                float a = (2.0f * kPi) * (static_cast<float>(s) / kSegs);
                float nx = cx + std::cos(a) * geo.rx;
                float ny = cy + std::sin(a) * geo.ry;
                push_tri(cx, cy, 0.0f, 0.0f, px, py, 0.0f, 0.0f, nx, ny, 0.0f, 0.0f, 255, 255, 255, 255);
                px = nx; py = ny;
            }
        } else if (geo.shape == ClipShape::Polygon && geo.poly.size() >= 3) {
            if (pre_tris) {
                for (size_t i = 0; i + 2 < pre_tris->size(); i += 3) {
                    const auto& a = (*pre_tris)[i + 0];
                    const auto& b = (*pre_tris)[i + 1];
                    const auto& c = (*pre_tris)[i + 2];
                    push_tri(a.first, a.second + shift_y, 0.0f, 0.0f,
                             b.first, b.second + shift_y, 0.0f, 0.0f,
                             c.first, c.second + shift_y, 0.0f, 0.0f, 255, 255, 255, 255);
                }
                return;
            }
            // Fallback ear-clipping triangulation if caller didn't supply cached triangles
            std::vector<std::pair<float, float>> pts;
            pts.reserve(geo.poly.size());
            for (const auto& pt : geo.poly) pts.emplace_back(pt.first, pt.second + shift_y);
            float area2 = 0.0f;
            for (size_t i = 0; i < pts.size(); ++i) {
                const auto& a = pts[i];
                const auto& b = pts[(i + 1) % pts.size()];
                area2 += a.first * b.second - b.first * a.second;
            }
            if (area2 < 0.0f) std::reverse(pts.begin(), pts.end());
            auto cross2 = [](std::pair<float, float> a, std::pair<float, float> b, std::pair<float, float> c) {
                return (b.first - a.first) * (c.second - a.second) - (b.second - a.second) * (c.first - a.first);
            };
            auto pt_in_tri = [&](std::pair<float, float> p, std::pair<float, float> a, std::pair<float, float> b, std::pair<float, float> c) {
                return cross2(a, b, p) >= 0.0f && cross2(b, c, p) >= 0.0f && cross2(c, a, p) >= 0.0f;
            };
            int guard = static_cast<int>(pts.size() * pts.size()) + 4;
            while (pts.size() > 3 && guard-- > 0) {
                bool clipped = false;
                for (size_t i = 0; i < pts.size(); ++i) {
                    const auto& a = pts[(i + pts.size() - 1) % pts.size()];
                    const auto& b = pts[i];
                    const auto& c = pts[(i + 1) % pts.size()];
                    if (cross2(a, b, c) <= 1e-4f) continue;
                    bool any_in = false;
                    for (size_t j = 0; j < pts.size(); ++j) {
                        if (j == i || j == (i + pts.size() - 1) % pts.size() || j == (i + 1) % pts.size()) continue;
                        if (pt_in_tri(pts[j], a, b, c)) { any_in = true; break; }
                    }
                    if (!any_in) {
                        push_tri(a.first, a.second, 0.0f, 0.0f, b.first, b.second, 0.0f, 0.0f, c.first, c.second, 0.0f, 0.0f, 255, 255, 255, 255);
                        pts.erase(pts.begin() + static_cast<ptrdiff_t>(i));
                        clipped = true;
                        break;
                    }
                }
                if (!clipped) break;
            }
            if (pts.size() >= 3) {
                for (size_t i = 1; i + 1 < pts.size(); ++i) {
                    push_tri(pts[0].first, pts[0].second, 0.0f, 0.0f,
                             pts[i].first, pts[i].second, 0.0f, 0.0f,
                             pts[i + 1].first, pts[i + 1].second, 0.0f, 0.0f, 255, 255, 255, 255);
                }
            }
        }
    }

    void push_rounded_rect(Rect r, CornerRadii radii, uint8_t cr, uint8_t cg, uint8_t cb, uint8_t ca) {
        if (r.empty() || ca == 0) return;
        set_tex(0);

        const CornerRadii rads = fit_radii(radii, r.w, r.h);
        if (rads.max_radius() < 0.75f) {
            push_quad(r.x, r.y, r.x + r.w, r.y + r.h, 0.0f, 0.0f, 0.0f, 0.0f, cr, cg, cb, ca);
            return;
        }

        constexpr int kSegs = 6;
        struct Corner { float cx, cy, rad, a0; };
        Corner cs[4] = {
            {r.x + r.w - rads.tr, r.y + rads.tr,       rads.tr, -kPi * 0.5f},
            {r.x + r.w - rads.br, r.y + r.h - rads.br, rads.br,  0.0f},
            {r.x + rads.bl,       r.y + r.h - rads.bl, rads.bl,  kPi * 0.5f},
            {r.x + rads.tl,       r.y + rads.tl,       rads.tl,  kPi},
        };

        float mx = r.x + r.w * 0.5f;
        float my = r.y + r.h * 0.5f;
        float first_x = 0.0f, first_y = 0.0f;
        float prev_x = 0.0f, prev_y = 0.0f;
        bool has_prev = false;

        auto emit_pt = [&](float px, float py) {
            if (!has_prev) {
                first_x = px;
                first_y = py;
                has_prev = true;
            } else {
                push_tri(mx, my, 0.0f, 0.0f, prev_x, prev_y, 0.0f, 0.0f, px, py, 0.0f, 0.0f, cr, cg, cb, ca);
            }
            prev_x = px;
            prev_y = py;
        };

        for (int c = 0; c < 4; ++c) {
            if (cs[c].rad < 0.5f) {
                emit_pt(cs[c].cx, cs[c].cy);
                continue;
            }
            for (int s = 0; s <= kSegs; ++s) {
                float a = cs[c].a0 + (kPi * 0.5f) * (static_cast<float>(s) / kSegs);
                emit_pt(cs[c].cx + std::cos(a) * cs[c].rad, cs[c].cy + std::sin(a) * cs[c].rad);
            }
        }
        push_tri(mx, my, 0.0f, 0.0f, prev_x, prev_y, 0.0f, 0.0f, first_x, first_y, 0.0f, 0.0f, cr, cg, cb, ca);
    }

    void push_rounded_rect(Rect r, float radius, uint8_t cr, uint8_t cg, uint8_t cb, uint8_t ca) {
        push_rounded_rect(r, CornerRadii::uniform(radius), cr, cg, cb, ca);
    }

    void push_rounded_textured_rect(Rect r, CornerRadii radii, float u0, float v0, float u1, float v1,
                                    uint8_t cr, uint8_t cg, uint8_t cb, uint8_t ca) {
        if (r.empty() || ca == 0) return;
        const CornerRadii rads = fit_radii(radii, r.w, r.h);
        if (rads.max_radius() < 0.75f) {
            push_quad(r.x, r.y, r.x + r.w, r.y + r.h, u0, v0, u1, v1, cr, cg, cb, ca);
            return;
        }

        constexpr int kSegs = 6;
        struct Corner { float cx, cy, rad, a0; };
        Corner cs[4] = {
            {r.x + r.w - rads.tr, r.y + rads.tr,       rads.tr, -kPi * 0.5f},
            {r.x + r.w - rads.br, r.y + r.h - rads.br, rads.br,  0.0f},
            {r.x + rads.bl,       r.y + r.h - rads.bl, rads.bl,  kPi * 0.5f},
            {r.x + rads.tl,       r.y + rads.tl,       rads.tl,  kPi},
        };

        auto map_u = [&](float x) { return u0 + ((x - r.x) / r.w) * (u1 - u0); };
        auto map_v = [&](float y) { return v0 + ((y - r.y) / r.h) * (v1 - v0); };
        float mx = r.x + r.w * 0.5f, my = r.y + r.h * 0.5f;
        float mu = (u0 + u1) * 0.5f, mv = (v0 + v1) * 0.5f;
        float fx = 0.0f, fy = 0.0f, fu = 0.0f, fv = 0.0f;
        float px = 0.0f, py = 0.0f, pu = 0.0f, pv = 0.0f;
        bool has_prev = false;

        auto emit_pt = [&](float x, float y) {
            float u = map_u(x), v = map_v(y);
            if (!has_prev) {
                fx = x; fy = y; fu = u; fv = v;
                has_prev = true;
            } else {
                push_tri(mx, my, mu, mv, px, py, pu, pv, x, y, u, v, cr, cg, cb, ca);
            }
            px = x; py = y; pu = u; pv = v;
        };

        for (int c = 0; c < 4; ++c) {
            if (cs[c].rad < 0.5f) {
                emit_pt(cs[c].cx, cs[c].cy);
                continue;
            }
            for (int s = 0; s <= kSegs; ++s) {
                float a = cs[c].a0 + (kPi * 0.5f) * (static_cast<float>(s) / kSegs);
                emit_pt(cs[c].cx + std::cos(a) * cs[c].rad, cs[c].cy + std::sin(a) * cs[c].rad);
            }
        }
        push_tri(mx, my, mu, mv, px, py, pu, pv, fx, fy, fu, fv, cr, cg, cb, ca);
    }

    void push_rounded_border_dashed(Rect r, CornerRadii radii, float bw, bool dotted,
                                    uint8_t cr, uint8_t cg, uint8_t cb, uint8_t ca) {
        if (r.empty() || bw <= 0.0f || ca == 0) return;
        set_tex(0);

        const CornerRadii rads = fit_radii(radii, r.w, r.h);
        Rect ir{r.x + bw, r.y + bw, std::max(0.0f, r.w - 2.0f * bw), std::max(0.0f, r.h - 2.0f * bw)};
        const CornerRadii irads = fit_radii({std::max(0.0f, rads.tl - bw), std::max(0.0f, rads.tr - bw),
                                             std::max(0.0f, rads.br - bw), std::max(0.0f, rads.bl - bw)},
                                            ir.w, ir.h);

        struct RingPt { float ox, oy, ix, iy; };
        constexpr int kSegs = 6;
        struct Corner { float ox, oy, ix, iy, rad, irad, a0; };
        Corner cs[4] = {
            {r.x + r.w - rads.tr, r.y + rads.tr,       ir.x + ir.w - irads.tr, ir.y + irads.tr,       rads.tr, irads.tr, -kPi * 0.5f},
            {r.x + r.w - rads.br, r.y + r.h - rads.br, ir.x + ir.w - irads.br, ir.y + ir.h - irads.br, rads.br, irads.br, 0.0f},
            {r.x + rads.bl,       r.y + r.h - rads.bl, ir.x + irads.bl,        ir.y + ir.h - irads.bl, rads.bl, irads.bl, kPi * 0.5f},
            {r.x + rads.tl,       r.y + rads.tl,       ir.x + irads.tl,        ir.y + irads.tl,        rads.tl, irads.tl, kPi},
        };

        std::array<RingPt, 4 * (kSegs + 1) + 1> ring;
        size_t ring_len = 0;
        for (int c = 0; c < 4; ++c) {
            if (cs[c].rad < 0.5f) {
                ring[ring_len++] = {cs[c].ox, cs[c].oy, cs[c].ix, cs[c].iy};
                continue;
            }
            for (int s = 0; s <= kSegs; ++s) {
                float a = cs[c].a0 + (kPi * 0.5f) * (static_cast<float>(s) / kSegs);
                float ca_ = std::cos(a), sa_ = std::sin(a);
                ring[ring_len++] = {cs[c].ox + ca_ * cs[c].rad, cs[c].oy + sa_ * cs[c].rad,
                                    cs[c].ix + ca_ * cs[c].irad, cs[c].iy + sa_ * cs[c].irad};
            }
        }
        ring[ring_len++] = ring[0];

        const float seg_len = dotted ? std::max(1.5f, bw) : std::max(4.0f, bw * 3.0f);
        const float period = dotted ? std::max(3.0f, bw * 2.5f) : std::max(7.0f, bw * 5.0f);
        float dist = 0.0f;
        for (size_t i = 0; i + 1 < ring_len; ++i) {
            const auto& p0 = ring[i];
            const auto& p1 = ring[i + 1];
            float mx0 = (p0.ox + p0.ix) * 0.5f, my0 = (p0.oy + p0.iy) * 0.5f;
            float mx1 = (p1.ox + p1.ix) * 0.5f, my1 = (p1.oy + p1.iy) * 0.5f;
            float slen = std::hypot(mx1 - mx0, my1 - my0);
            if (slen < 1e-4f) continue;

            float pos = 0.0f;
            while (pos < slen - 1e-4f) {
                float phase = std::fmod(dist, period);
                bool on = (phase < seg_len);
                float rem = on ? (seg_len - phase) : (period - phase);
                float take = std::min(rem, slen - pos);
                if (on && take > 1e-4f) {
                    float t0 = pos / slen;
                    float t1 = (pos + take) / slen;
                    auto lerp_pt = [](const RingPt& a, const RingPt& b, float t) -> RingPt {
                        return {a.ox + (b.ox - a.ox) * t, a.oy + (b.oy - a.oy) * t,
                                a.ix + (b.ix - a.ix) * t, a.iy + (b.iy - a.iy) * t};
                    };
                    RingPt a = lerp_pt(p0, p1, t0);
                    RingPt b = lerp_pt(p0, p1, t1);
                    push_tri(a.ox, a.oy, 0.0f, 0.0f, a.ix, a.iy, 0.0f, 0.0f, b.ix, b.iy, 0.0f, 0.0f, cr, cg, cb, ca);
                    push_tri(a.ox, a.oy, 0.0f, 0.0f, b.ix, b.iy, 0.0f, 0.0f, b.ox, b.oy, 0.0f, 0.0f, cr, cg, cb, ca);
                }
                pos += take;
                dist += take;
            }
        }
    }

    void push_rounded_border(Rect r, CornerRadii radii, float bw, uint8_t cr, uint8_t cg, uint8_t cb, uint8_t ca) {
        if (r.empty() || bw <= 0.0f || ca == 0) return;
        set_tex(0);

        const CornerRadii rads = fit_radii(radii, r.w, r.h);
        Rect ir{r.x + bw, r.y + bw, std::max(0.0f, r.w - 2.0f * bw), std::max(0.0f, r.h - 2.0f * bw)};
        const CornerRadii irads = fit_radii({std::max(0.0f, rads.tl - bw), std::max(0.0f, rads.tr - bw),
                                             std::max(0.0f, rads.br - bw), std::max(0.0f, rads.bl - bw)},
                                            ir.w, ir.h);

        constexpr int kSegs = 6;
        struct Corner { float ox, oy, ix, iy, rad, irad, a0; };
        Corner cs[4] = {
            {r.x + r.w - rads.tr, r.y + rads.tr,       ir.x + ir.w - irads.tr, ir.y + irads.tr,       rads.tr, irads.tr, -kPi * 0.5f},
            {r.x + r.w - rads.br, r.y + r.h - rads.br, ir.x + ir.w - irads.br, ir.y + ir.h - irads.br, rads.br, irads.br, 0.0f},
            {r.x + rads.bl,       r.y + r.h - rads.bl, ir.x + irads.bl,        ir.y + ir.h - irads.bl, rads.bl, irads.bl, kPi * 0.5f},
            {r.x + rads.tl,       r.y + rads.tl,       ir.x + irads.tl,        ir.y + irads.tl,        rads.tl, irads.tl, kPi},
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
            if (cs[c].rad < 0.5f) {
                emit_seg(cs[c].ox, cs[c].oy, cs[c].ix, cs[c].iy);
                continue;
            }
            for (int s = 0; s <= kSegs; ++s) {
                float a = cs[c].a0 + (kPi * 0.5f) * (static_cast<float>(s) / kSegs);
                float ca_ = std::cos(a);
                float sa_ = std::sin(a);
                emit_seg(cs[c].ox + ca_ * cs[c].rad, cs[c].oy + sa_ * cs[c].rad,
                         cs[c].ix + ca_ * cs[c].irad, cs[c].iy + sa_ * cs[c].irad);
            }
        }
        emit_seg(f_ox, f_oy, f_ix, f_iy);
    }
};

void emit_rounded_rect_tris(std::vector<float>& out, Rect r, CornerRadii radii) {
    if (r.empty()) return;
    const CornerRadii rads = fit_radii(radii, r.w, r.h);
    if (rads.max_radius() < 0.75f) {
        const float x0 = r.x, y0 = r.y, x1 = r.x + r.w, y1 = r.y + r.h;
        const float q[12] = {x0, y0, x1, y0, x1, y1, x0, y0, x1, y1, x0, y1};
        out.insert(out.end(), q, q + 12);
        return;
    }
    constexpr int kSegs = 6;
    struct Corner { float cx, cy, rad, a0; };
    Corner cs[4] = {
        {r.x + r.w - rads.tr, r.y + rads.tr,       rads.tr, -kPi * 0.5f},
        {r.x + r.w - rads.br, r.y + r.h - rads.br, rads.br,  0.0f},
        {r.x + rads.bl,       r.y + r.h - rads.bl, rads.bl,  kPi * 0.5f},
        {r.x + rads.tl,       r.y + rads.tl,       rads.tl,  kPi},
    };
    const float mx = r.x + r.w * 0.5f, my = r.y + r.h * 0.5f;
    float fx = 0.0f, fy = 0.0f, px = 0.0f, py = 0.0f;
    bool has_prev = false;
    auto emit_pt = [&](float x, float y) {
        if (!has_prev) {
            fx = x; fy = y; has_prev = true;
        } else {
            const float tri[6] = {mx, my, px, py, x, y};
            out.insert(out.end(), tri, tri + 6);
        }
        px = x; py = y;
    };
    for (int c = 0; c < 4; ++c) {
        if (cs[c].rad < 0.5f) {
            emit_pt(cs[c].cx, cs[c].cy);
            continue;
        }
        for (int s = 0; s <= kSegs; ++s) {
            float a = cs[c].a0 + (kPi * 0.5f) * (static_cast<float>(s) / kSegs);
            emit_pt(cs[c].cx + std::cos(a) * cs[c].rad, cs[c].cy + std::sin(a) * cs[c].rad);
        }
    }
    const float tri[6] = {mx, my, px, py, fx, fy};
    out.insert(out.end(), tri, tri + 6);
}

void emit_clip_geo_tris(std::vector<float>& out, const ClipGeo& geo, float shift_y,
                        const std::vector<std::pair<float, float>>* pre_tris) {
    if (geo.shape == ClipShape::Circle || geo.shape == ClipShape::Ellipse) {
        if (geo.rx <= 0.0f || geo.ry <= 0.0f) return;
        constexpr int kSegs = 32;
        const float cx = geo.cx, cy = geo.cy + shift_y;
        float px = cx + geo.rx, py = cy;
        for (int s = 1; s <= kSegs; ++s) {
            float a = (2.0f * kPi) * (static_cast<float>(s) / kSegs);
            float nx = cx + std::cos(a) * geo.rx;
            float ny = cy + std::sin(a) * geo.ry;
            const float tri[6] = {cx, cy, px, py, nx, ny};
            out.insert(out.end(), tri, tri + 6);
            px = nx; py = ny;
        }
    } else if (geo.shape == ClipShape::Polygon && pre_tris) {
        out.reserve(out.size() + pre_tris->size() * 2);
        for (size_t i = 0; i + 2 < pre_tris->size(); i += 3) {
            const auto& a = (*pre_tris)[i + 0];
            const auto& b = (*pre_tris)[i + 1];
            const auto& c = (*pre_tris)[i + 2];
            const float tri[6] = {a.first, a.second + shift_y,
                                  b.first, b.second + shift_y,
                                  c.first, c.second + shift_y};
            out.insert(out.end(), tri, tri + 6);
        }
    }
}

void emit_rounded_border_dashed_tris(std::vector<float>& out, Rect r, CornerRadii radii, float bw, bool dotted) {
    if (r.empty() || bw <= 0.0f) return;
    const CornerRadii rads = fit_radii(radii, r.w, r.h);
    Rect ir{r.x + bw, r.y + bw, std::max(0.0f, r.w - 2.0f * bw), std::max(0.0f, r.h - 2.0f * bw)};
    const CornerRadii irads = fit_radii({std::max(0.0f, rads.tl - bw), std::max(0.0f, rads.tr - bw),
                                         std::max(0.0f, rads.br - bw), std::max(0.0f, rads.bl - bw)},
                                        ir.w, ir.h);
    struct RingPt { float ox, oy, ix, iy; };
    constexpr int kSegs = 6;
    struct Corner { float ox, oy, ix, iy, rad, irad, a0; };
    Corner cs[4] = {
        {r.x + r.w - rads.tr, r.y + rads.tr,       ir.x + ir.w - irads.tr, ir.y + irads.tr,       rads.tr, irads.tr, -kPi * 0.5f},
        {r.x + r.w - rads.br, r.y + r.h - rads.br, ir.x + ir.w - irads.br, ir.y + ir.h - irads.br, rads.br, irads.br, 0.0f},
        {r.x + rads.bl,       r.y + r.h - rads.bl, ir.x + irads.bl,        ir.y + ir.h - irads.bl, rads.bl, irads.bl, kPi * 0.5f},
        {r.x + rads.tl,       r.y + rads.tl,       ir.x + irads.tl,        ir.y + irads.tl,        rads.tl, irads.tl, kPi},
    };
    std::array<RingPt, 4 * (kSegs + 1) + 1> ring;
    size_t ring_len = 0;
    for (int c = 0; c < 4; ++c) {
        if (cs[c].rad < 0.5f) {
            ring[ring_len++] = {cs[c].ox, cs[c].oy, cs[c].ix, cs[c].iy};
            continue;
        }
        for (int s = 0; s <= kSegs; ++s) {
            float a = cs[c].a0 + (kPi * 0.5f) * (static_cast<float>(s) / kSegs);
            float ca_ = std::cos(a), sa_ = std::sin(a);
            ring[ring_len++] = {cs[c].ox + ca_ * cs[c].rad, cs[c].oy + sa_ * cs[c].rad,
                                cs[c].ix + ca_ * cs[c].irad, cs[c].iy + sa_ * cs[c].irad};
        }
    }
    ring[ring_len++] = ring[0];
    const float seg_len = dotted ? std::max(1.5f, bw) : std::max(4.0f, bw * 3.0f);
    const float period = dotted ? std::max(3.0f, bw * 2.5f) : std::max(7.0f, bw * 5.0f);
    float dist = 0.0f;
    for (size_t i = 0; i + 1 < ring_len; ++i) {
        const auto& p0 = ring[i];
        const auto& p1 = ring[i + 1];
        float mx0 = (p0.ox + p0.ix) * 0.5f, my0 = (p0.oy + p0.iy) * 0.5f;
        float mx1 = (p1.ox + p1.ix) * 0.5f, my1 = (p1.oy + p1.iy) * 0.5f;
        float slen = std::hypot(mx1 - mx0, my1 - my0);
        if (slen < 1e-4f) continue;
        float pos = 0.0f;
        while (pos < slen - 1e-4f) {
            float phase = std::fmod(dist, period);
            bool on = (phase < seg_len);
            float rem = on ? (seg_len - phase) : (period - phase);
            float take = std::min(rem, slen - pos);
            if (on && take > 1e-4f) {
                float t0 = pos / slen;
                float t1 = (pos + take) / slen;
                auto lerp_pt = [](const RingPt& a, const RingPt& b, float t) -> RingPt {
                    return {a.ox + (b.ox - a.ox) * t, a.oy + (b.oy - a.oy) * t,
                            a.ix + (b.ix - a.ix) * t, a.iy + (b.iy - a.iy) * t};
                };
                RingPt a = lerp_pt(p0, p1, t0);
                RingPt b = lerp_pt(p0, p1, t1);
                const float q[12] = {a.ox, a.oy, a.ix, a.iy, b.ix, b.iy,
                                     a.ox, a.oy, b.ix, b.iy, b.ox, b.oy};
                out.insert(out.end(), q, q + 12);
            }
            pos += take;
            dist += take;
        }
    }
}

uint64_t gradient_params_hash(const GpuGradientParams& gp, float w, float h) {
    uint64_t hash = 14695981039346656037ULL;
    auto mix_u32 = [&](uint32_t v) { hash ^= v; hash *= 1099511628211ULL; };
    auto mix_f = [&](float f) {
        if (f == 0.0f) f = 0.0f;
        uint32_t b = 0; std::memcpy(&b, &f, 4);
        mix_u32(b);
    };
    mix_u32(static_cast<uint32_t>(gp.kind) | (gp.repeating ? 0x10u : 0u) |
            (static_cast<uint32_t>(gp.stop_count) << 8));
    mix_f(w); mix_f(h);
    mix_f(gp.x0); mix_f(gp.y0); mix_f(gp.x1); mix_f(gp.y1);
    const int n = std::clamp(gp.stop_count, 0, kMaxGpuGradientStops);
    for (int i = 0; i < n; ++i) {
        mix_f(gp.stops[i].position);
        const Color& c = gp.stops[i].color;
        mix_u32((static_cast<uint32_t>(c.r) << 24) | (static_cast<uint32_t>(c.g) << 16) |
                (static_cast<uint32_t>(c.b) << 8) | c.a);
    }
    return hash;
}

uint64_t polygon_hash(const std::vector<std::pair<float, float>>& poly) {
    uint64_t h = 14695981039346656037ULL;
    auto mix_f = [&](float f) {
        if (f == 0.0f) f = 0.0f;
        uint32_t b = 0;
        std::memcpy(&b, &f, 4);
        h ^= b;
        h *= 1099511628211ULL;
    };
    h ^= poly.size();
    h *= 1099511628211ULL;
    for (const auto& p : poly) {
        mix_f(p.first);
        mix_f(p.second);
    }
    return h;
}

} // namespace

struct GlRenderer::Impl {
    bool   ready = false;
    GLint  stencil_bits = 0;
    GLuint atlas_tex = 0;
    bool   atlas_r8 = false;
    std::vector<uint8_t> atlas_pixels;
    int    pen_x = 1, pen_y = 1, row_h = 0;
    bool   atlas_dirty = false;
    bool   atlas_allocated = false;
    int    atlas_dirty_y0 = kAtlasSize;
    int    atlas_dirty_y1 = 0;
    uint64_t frame_tick = 0;
    std::unordered_map<AtlasGlyphKey, AtlasEntry, AtlasGlyphKeyHash> glyphs;
    GlBatch batch;
    GlGpuAccel gpu_accel;
    std::vector<GpuGlyphQuad> glyph_quad_scratch;
    std::vector<float>        tri_scratch;

    static constexpr size_t kMaxFilteredTex = 64;
    struct FilteredTexKey {
        uint64_t image_id = 0;
        int      w = 0;
        int      h = 0;
        uint32_t params = 0;
        bool operator==(const FilteredTexKey& o) const {
            return image_id == o.image_id && w == o.w && h == o.h && params == o.params;
        }
    };
    struct FilteredTexHash {
        size_t operator()(const FilteredTexKey& k) const {
            uint64_t h = k.image_id * 0x9E3779B97F4A7C15ULL;
            h ^= (static_cast<uint64_t>(k.w) << 32) | static_cast<uint32_t>(k.h);
            h *= 0xBF58476D1CE4E5B9ULL;
            h ^= static_cast<uint64_t>(k.params) << 17;
            return static_cast<size_t>(h ^ (h >> 31));
        }
    };
    struct FilteredTexEntry {
        GLuint   tex = 0;
        int      w = 0;
        int      h = 0;
        uint32_t content_version = 0;
        uint64_t anim_version = 0;
        uint64_t last_used = 0;
    };
    std::unordered_map<FilteredTexKey, FilteredTexEntry, FilteredTexHash> filtered_tex;

    // GL-thread-only texture table keyed by Image::image_id (eliminates cross-thread gl_tex_id races)
    struct ImageTexEntry {
        GLuint   tex = 0;
        int      w = 0;
        int      h = 0;
        uint32_t content_version = 0;
        uint64_t anim_version = 0;
        uint64_t mip_version = 0;
        uint64_t last_used = 0;
    };
    std::unordered_map<uint64_t, ImageTexEntry> image_tex;

    // Fallback cached gradient textures used ONLY when !gpu_accel.available()
    static constexpr size_t kMaxFallbackGradTex = 64;
    struct FallbackGradEntry {
        GLuint   tex = 0;
        uint64_t last_used = 0;
    };
    std::unordered_map<uint64_t, FallbackGradEntry> fallback_grad_tex;

    // Layers of sticky, fixed and chrome content, drawn once by the software rasteriser.
    static constexpr size_t kMaxLayerTexBytes = size_t{128} << 20;
    struct LayerTex {
        GLuint   tex = 0;
        int      x = 0, y = 0, w = 0, h = 0; // position in the scaled coordinates of the list
        uint64_t last_used = 0;
    };
    std::unordered_map<uint64_t, LayerTex> layer_tex;
    size_t layer_tex_bytes = 0;

    // Returns the texture of the layer starting at command `push`, or null if nothing is visible.
    const LayerTex* ensure_layer_tex(const std::vector<DrawCmd>& cmds, const DisplayIndex& index, size_t push,
                                     FontEngine& fonts, float scale, Rect visible, int vw, int vh) {
        const GroupInfo& g = *index.group_at(push);
        const float o = filter_outset(cmds[push].layer->filters) + 1.0f / scale;
        const Rect whole{g.content.x - o, g.content.y - o, g.content.w + o * 2.0f, g.content.h + o * 2.0f};
        // A layer that is not much larger than the window is drawn whole, so scrolling reuses it.
        const float budget = 4.0f * static_cast<float>(vw) * static_cast<float>(vh);
        GLint max_side = 0;
        glGetIntegerv(GL_MAX_TEXTURE_SIZE, &max_side);
        if (whole.w * whole.h * scale * scale <= budget &&
            std::max(whole.w, whole.h) * scale + 2.0f <= static_cast<float>(max_side)) {
            visible = whole;
        } else {
            const float block = 256.0f / scale;
            const float x0 = std::floor(visible.x / block) * block, y0 = std::floor(visible.y / block) * block;
            visible = rect_intersect(whole, {x0, y0, std::ceil((visible.x + visible.w) / block) * block - x0,
                                             std::ceil((visible.y + visible.h) / block) * block - y0});
            if (visible.empty()) return nullptr;
        }
        uint64_t key = 14695981039346656037ULL;
        // Opacity and blending apply when the texture is drawn and are left out of the key.
        DrawCmd head = DisplayList::push_layer_cmd(std::make_shared<LayerParams>(
            LayerParams{1.0f, BlendMode::Normal, cmds[push].layer->filters}));
        head.rect = visible;
        head.blur = scale;
        head.radius = scale;
        key = hash_draw_cmd(key, head);
        for (size_t i = push + 1; i < g.end; ++i) key = hash_draw_cmd(key, cmds[i]);
        auto it = layer_tex.find(key);
        if (it == layer_tex.end()) {
            LayerBitmap bm;
            if (!SoftwareRenderer::render_layer(cmds, index, push, fonts, scale, visible, bm)) return nullptr;
            const size_t bytes = bm.rgba.size();
            while (!layer_tex.empty() && layer_tex_bytes + bytes > kMaxLayerTexBytes) {
                auto victim = layer_tex.begin();
                for (auto lt = layer_tex.begin(); lt != layer_tex.end(); ++lt)
                    if (lt->second.last_used < victim->second.last_used) victim = lt;
                drop_layer_tex(victim);
            }
            LayerTex e;
            e.x = bm.x; e.y = bm.y; e.w = bm.w; e.h = bm.h;
            glGenTextures(1, &e.tex);
            glBindTexture(GL_TEXTURE_2D, e.tex);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, kClampToEdge);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, kClampToEdge);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, e.w, e.h, 0, GL_RGBA, GL_UNSIGNED_BYTE, bm.rgba.data());
            if (gpu_accel.available()) gpu_accel.invalidate_tex0();
            layer_tex_bytes += bytes;
            it = layer_tex.emplace(key, e).first;
        }
        it->second.last_used = frame_tick;
        return &it->second;
    }

    std::unordered_map<uint64_t, LayerTex>::iterator
    drop_layer_tex(std::unordered_map<uint64_t, LayerTex>::iterator it) {
        glDeleteTextures(1, &it->second.tex);
        if (gpu_accel.available()) gpu_accel.invalidate_tex0();
        layer_tex_bytes -= static_cast<size_t>(it->second.w) * static_cast<size_t>(it->second.h) * 4u;
        return layer_tex.erase(it);
    }

    // Frees layers that were not drawn for a while, such as the steps of an animation.
    void expire_layer_tex() {
        constexpr uint64_t kKeepFrames = 30;
        for (auto it = layer_tex.begin(); it != layer_tex.end();)
            it = it->second.last_used + kKeepFrames < frame_tick ? drop_layer_tex(it) : std::next(it);
    }

    static constexpr size_t kMaxPolyCache = 64;
    struct PolyTriCacheEntry {
        std::vector<std::pair<float, float>> poly;
        std::vector<std::pair<float, float>> tris;
        uint64_t last_used = 0;
    };
    std::unordered_map<uint64_t, PolyTriCacheEntry> poly_tri_cache;

    const std::vector<std::pair<float, float>>& get_polygon_tris(const ClipGeo& geo) {
        const uint64_t key = polygon_hash(geo.poly);
        auto it = poly_tri_cache.find(key);
        if (it != poly_tri_cache.end() && it->second.poly == geo.poly) {
            it->second.last_used = frame_tick;
            return it->second.tris;
        }
        if (poly_tri_cache.size() >= kMaxPolyCache) {
            auto victim = poly_tri_cache.begin();
            for (auto pit = poly_tri_cache.begin(); pit != poly_tri_cache.end(); ++pit) {
                if (pit->second.last_used < victim->second.last_used) victim = pit;
            }
            poly_tri_cache.erase(victim);
        }
        PolyTriCacheEntry entry;
        entry.poly = geo.poly;
        entry.last_used = frame_tick;
        std::vector<std::pair<float, float>> pts = geo.poly;
        float area2 = 0.0f;
        for (size_t i = 0; i < pts.size(); ++i) {
            const auto& a = pts[i];
            const auto& b = pts[(i + 1) % pts.size()];
            area2 += a.first * b.second - b.first * a.second;
        }
        if (area2 < 0.0f) std::reverse(pts.begin(), pts.end());
        auto cross2 = [](std::pair<float, float> a, std::pair<float, float> b, std::pair<float, float> c) {
            return (b.first - a.first) * (c.second - a.second) - (b.second - a.second) * (c.first - a.first);
        };
        auto pt_in_tri = [&](std::pair<float, float> p, std::pair<float, float> a, std::pair<float, float> b, std::pair<float, float> c) {
            return cross2(a, b, p) >= 0.0f && cross2(b, c, p) >= 0.0f && cross2(c, a, p) >= 0.0f;
        };
        entry.tris.reserve(pts.size() * 3);
        int guard = static_cast<int>(pts.size() * pts.size()) + 4;
        while (pts.size() > 3 && guard-- > 0) {
            bool clipped = false;
            for (size_t i = 0; i < pts.size(); ++i) {
                const auto& a = pts[(i + pts.size() - 1) % pts.size()];
                const auto& b = pts[i];
                const auto& c = pts[(i + 1) % pts.size()];
                if (cross2(a, b, c) <= 1e-4f) continue;
                bool any_in = false;
                for (size_t j = 0; j < pts.size(); ++j) {
                    if (j == i || j == (i + pts.size() - 1) % pts.size() || j == (i + 1) % pts.size()) continue;
                    if (pt_in_tri(pts[j], a, b, c)) { any_in = true; break; }
                }
                if (!any_in) {
                    entry.tris.push_back(a);
                    entry.tris.push_back(b);
                    entry.tris.push_back(c);
                    pts.erase(pts.begin() + static_cast<ptrdiff_t>(i));
                    clipped = true;
                    break;
                }
            }
            if (!clipped) break;
        }
        if (pts.size() >= 3) {
            for (size_t i = 1; i + 1 < pts.size(); ++i) {
                entry.tris.push_back(pts[0]);
                entry.tris.push_back(pts[i]);
                entry.tris.push_back(pts[i + 1]);
            }
        }
        auto& slot = poly_tri_cache[key];
        slot = std::move(entry);
        return slot.tris;
    }

    void clear_filtered_textures() {
        while (!layer_tex.empty()) drop_layer_tex(layer_tex.begin());
        for (auto& kv : image_tex) {
            if (kv.second.tex != 0) glDeleteTextures(1, &kv.second.tex);
        }
        image_tex.clear();
        for (auto& kv : filtered_tex) {
            if (kv.second.tex != 0) glDeleteTextures(1, &kv.second.tex);
        }
        filtered_tex.clear();
        for (auto& kv : fallback_grad_tex) {
            if (kv.second.tex != 0) glDeleteTextures(1, &kv.second.tex);
        }
        fallback_grad_tex.clear();
    }

    void reclaim_retired_textures(TileCache* cache = nullptr) {
        expire_layer_tex();
        bool deleted_any = false;
        std::vector<uint64_t> retired_imgs;
        drain_retired_image_ids(retired_imgs);
        if (!retired_imgs.empty()) {
            for (uint64_t img_id : retired_imgs) {
                auto it = image_tex.find(img_id);
                if (it != image_tex.end()) {
                    if (it->second.tex != 0) {
                        glDeleteTextures(1, &it->second.tex);
                        deleted_any = true;
                    }
                    image_tex.erase(it);
                }
                if (!filtered_tex.empty()) {
                    for (auto fit = filtered_tex.begin(); fit != filtered_tex.end();) {
                        if (fit->first.image_id == img_id) {
                            if (fit->second.tex != 0) {
                                glDeleteTextures(1, &fit->second.tex);
                                deleted_any = true;
                            }
                            fit = filtered_tex.erase(fit);
                        } else {
                            ++fit;
                        }
                    }
                }
            }
        }
        std::vector<uint32_t> retired;
        drain_retired_gl_textures(retired);
        if (cache) cache->take_retired_gl_textures(retired);
        for (uint32_t id : retired) {
            if (id != 0) {
                GLuint tid = static_cast<GLuint>(id);
                glDeleteTextures(1, &tid);
                deleted_any = true;
            }
        }
        if (deleted_any && gpu_accel.available()) gpu_accel.invalidate_tex0();
    }

    void reset_atlas() {
        const size_t bpp = atlas_r8 ? 1u : 4u;
        atlas_pixels.assign(static_cast<size_t>(kAtlasSize) * kAtlasSize * bpp, 0);
        pen_x = 1; pen_y = 1; row_h = 0;
        glyphs.clear();
        atlas_dirty = true;
        atlas_dirty_y0 = 0;
        atlas_dirty_y1 = kAtlasSize;
    }

    const AtlasEntry& get_glyph(FontEngine& fonts, uint32_t cp, FontFamily fam, float sz, int weight, bool italic,
                                const FontFamilyList* families = nullptr) {
        int px = std::clamp(static_cast<int>(std::round(sz)), 6, 128);
        AtlasGlyphKey key{fonts.font_cache_key(fam, weight, italic, families), cp, static_cast<uint16_t>(px)};
        auto it = glyphs.find(key);
        if (it != glyphs.end()) return it->second;

        const GlyphBitmap& g = fonts.glyph(cp, fam, sz, weight, italic, families);
        AtlasEntry e;
        e.w = g.width; e.h = g.height;
        e.bx = g.bearing_x; e.by = g.bearing_y;
        e.adv = g.advance;

        if (g.width > 0 && g.height > 0 && g.width < kAtlasSize - 2 && g.height < kAtlasSize - 2) {
            if (atlas_pixels.empty()) reset_atlas();
            if (pen_x + g.width + 1 >= kAtlasSize) {
                pen_x = 1;
                pen_y += row_h + 1;
                row_h = 0;
            }
            if (pen_y + g.height + 1 >= kAtlasSize) {
                if (gpu_accel.available()) gpu_accel.flush();
                else batch.flush();
                reset_atlas();
            }

            if (atlas_r8) {
                for (int y = 0; y < g.height; ++y) {
                    uint8_t* dst = atlas_pixels.data() + static_cast<size_t>(pen_y + y) * kAtlasSize + pen_x;
                    const uint8_t* src = g.alpha.data() + static_cast<size_t>(y) * g.width;
                    std::memcpy(dst, src, static_cast<size_t>(g.width));
                }
            } else {
                for (int y = 0; y < g.height; ++y) {
                    uint8_t* dst = atlas_pixels.data() + (static_cast<size_t>(pen_y + y) * kAtlasSize + pen_x) * 4;
                    const uint8_t* src = g.alpha.data() + static_cast<size_t>(y) * g.width;
                    for (int x = 0; x < g.width; ++x) {
                        std::memset(dst + x * 4, src[x], 4);
                    }
                }
            }
            e.u0 = static_cast<float>(pen_x) / kAtlasSize;
            e.v0 = static_cast<float>(pen_y) / kAtlasSize;
            e.u1 = static_cast<float>(pen_x + g.width) / kAtlasSize;
            e.v1 = static_cast<float>(pen_y + g.height) / kAtlasSize;
            atlas_dirty_y0 = std::min(atlas_dirty_y0, pen_y);
            atlas_dirty_y1 = std::max(atlas_dirty_y1, pen_y + g.height);
            pen_x += g.width + 1;
            row_h = std::max(row_h, g.height);
            atlas_dirty = true;
        }
        return glyphs.emplace(key, e).first->second;
    }

    void flush_atlas() {
        if (!atlas_dirty || atlas_pixels.empty()) return;
        if (atlas_tex == 0) {
            glGenTextures(1, &atlas_tex);
            glBindTexture(GL_TEXTURE_2D, atlas_tex);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        } else {
            glBindTexture(GL_TEXTURE_2D, atlas_tex);
        }
        if (atlas_r8) {
            const bool use_r8 = (gpu_accel.glsl_version() >= 130);
            const GLint ifmt = use_r8 ? 0x8229 /* GL_R8 */ : 0x1909 /* GL_LUMINANCE */;
            const GLenum fmt = use_r8 ? 0x1903 /* GL_RED */ : 0x1909 /* GL_LUMINANCE */;
            glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
            if (!atlas_allocated) {
                glTexImage2D(GL_TEXTURE_2D, 0, ifmt, kAtlasSize, kAtlasSize, 0,
                             fmt, GL_UNSIGNED_BYTE, atlas_pixels.data());
                atlas_allocated = true;
            } else if (atlas_dirty_y1 > atlas_dirty_y0) {
                const int y0 = std::clamp(atlas_dirty_y0, 0, kAtlasSize - 1);
                const int y1 = std::clamp(atlas_dirty_y1, y0 + 1, kAtlasSize);
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, y0, kAtlasSize, y1 - y0,
                                fmt, GL_UNSIGNED_BYTE,
                                atlas_pixels.data() + static_cast<size_t>(y0) * kAtlasSize);
            }
            glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        } else {
            if (!atlas_allocated) {
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, kAtlasSize, kAtlasSize, 0,
                             GL_RGBA, GL_UNSIGNED_BYTE, atlas_pixels.data());
                atlas_allocated = true;
            } else if (atlas_dirty_y1 > atlas_dirty_y0) {
                const int y0 = std::clamp(atlas_dirty_y0, 0, kAtlasSize - 1);
                const int y1 = std::clamp(atlas_dirty_y1, y0 + 1, kAtlasSize);
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, y0, kAtlasSize, y1 - y0,
                                GL_RGBA, GL_UNSIGNED_BYTE,
                                atlas_pixels.data() + static_cast<size_t>(y0) * kAtlasSize * 4);
            }
        }
        if (gpu_accel.available()) gpu_accel.invalidate_tex0();
        atlas_dirty = false;
        atlas_dirty_y0 = kAtlasSize;
        atlas_dirty_y1 = 0;
    }

    GLuint ensure_fallback_gradient_tex(const GpuGradientParams& gp, float w, float h) {
        const uint64_t key = gradient_params_hash(gp, w, h);
        auto it = fallback_grad_tex.find(key);
        if (it != fallback_grad_tex.end()) {
            it->second.last_used = frame_tick;
            return it->second.tex;
        }
        if (fallback_grad_tex.size() >= kMaxFallbackGradTex) {
            auto victim = fallback_grad_tex.begin();
            for (auto git = fallback_grad_tex.begin(); git != fallback_grad_tex.end(); ++git) {
                if (git->second.last_used < victim->second.last_used) victim = git;
            }
            if (victim->second.tex != 0) glDeleteTextures(1, &victim->second.tex);
            fallback_grad_tex.erase(victim);
        }
        const int gw = (gp.kind == GpuGradientKind::Conic || gp.repeating) ? 128 : 64;
        const int gh = gw;
        std::vector<uint8_t> rgba(static_cast<size_t>(gw) * static_cast<size_t>(gh) * 4u);
        const int n = std::clamp(gp.stop_count, 1, kMaxGpuGradientStops);
        const float s0 = gp.stops[0].position, s1 = gp.stops[n - 1].position, period = s1 - s0;
        const bool do_rep = gp.repeating && n >= 2 && period > 1e-4f;
        const float ldx = gp.x1 - gp.x0, ldy = gp.y1 - gp.y0;
        const float lin_inv = 1.0f / std::max(ldx * ldx + ldy * ldy, 1e-6f);
        const float inv_rx = 1.0f / std::max(gp.x1, 1e-4f);
        const float inv_ry = 1.0f / std::max(gp.y1, 1e-4f);
        constexpr float kInvTwoPi = 0.15915494309189535f;
        auto sample = [&](float t) -> Color {
            if (do_rep) { t = s0 + std::fmod(t - s0, period); if (t < s0) t += period; }
            if (t <= gp.stops[0].position) return gp.stops[0].color;
            if (t >= gp.stops[n - 1].position) return gp.stops[n - 1].color;
            for (int i = 0; i + 1 < n; ++i) {
                if (t >= gp.stops[i].position && t <= gp.stops[i + 1].position) {
                    float span = gp.stops[i + 1].position - gp.stops[i].position;
                    if (span < 1e-5f) return gp.stops[i + 1].color;
                    float f = (t - gp.stops[i].position) / span;
                    const Color& c0 = gp.stops[i].color;
                    const Color& c1 = gp.stops[i + 1].color;
                    return {
                        clamp_u8(c0.r + (c1.r - c0.r) * f),
                        clamp_u8(c0.g + (c1.g - c0.g) * f),
                        clamp_u8(c0.b + (c1.b - c0.b) * f),
                        clamp_u8(c0.a + (c1.a - c0.a) * f)
                    };
                }
            }
            return gp.stops[n - 1].color;
        };
        for (int y = 0; y < gh; ++y) {
            float ly = ((static_cast<float>(y) + 0.5f) / static_cast<float>(gh)) * h;
            for (int x = 0; x < gw; ++x) {
                float lx = ((static_cast<float>(x) + 0.5f) / static_cast<float>(gw)) * w;
                float t = 0.0f;
                if (gp.kind == GpuGradientKind::Linear) {
                    t = ((lx - gp.x0) * ldx + (ly - gp.y0) * ldy) * lin_inv;
                } else if (gp.kind == GpuGradientKind::Radial) {
                    float dx = (lx - gp.x0) * inv_rx, dy = (ly - gp.y0) * inv_ry;
                    t = std::sqrt(dx * dx + dy * dy);
                } else {
                    float ang = std::atan2(lx - gp.x0, -(ly - gp.y0)) - gp.x1;
                    t = ang * kInvTwoPi; t -= std::floor(t);
                }
                Color c = sample(t);
                size_t idx = (static_cast<size_t>(y) * gw + static_cast<size_t>(x)) * 4u;
                const uint8_t s[4] = {c.r, c.g, c.b, c.a};
                premultiply_px(s, rgba.data() + idx);
            }
        }
        GLuint id = 0;
        glGenTextures(1, &id);
        glBindTexture(GL_TEXTURE_2D, id);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, kClampToEdge);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, kClampToEdge);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, gw, gh, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
        fallback_grad_tex[key] = {id, frame_tick};
        return id;
    }

    GLuint ensure_image_tex(const Image& img, float invert = 0.0f,
                            float grayscale = 0.0f, float brightness = 1.0f,
                            ImageTexEntry** out_entry = nullptr) {
        const uint32_t inv_q = static_cast<uint32_t>(clamp_u8(invert * 255.0f));
        const uint32_t gs_q = static_cast<uint32_t>(clamp_u8(grayscale * 255.0f));
        const uint32_t br_q = static_cast<uint32_t>(std::clamp(static_cast<int>(std::round(brightness * 100.0f)), 0, 1000));
        const bool has_filter = inv_q > 0u || gs_q > 0u || br_q != 100u;

        // Lock-free fast path when GPU texture is already synced to current image versions
        if (!has_filter) {
            const uint32_t img_cv = img.content_version.load(std::memory_order_acquire);
            const uint64_t img_av = img.anim_version.load(std::memory_order_acquire);
            auto it = image_tex.find(img.image_id);
            if (it != image_tex.end() && it->second.tex != 0 &&
                it->second.content_version == img_cv && it->second.anim_version == img_av) {
                it->second.last_used = frame_tick;
                if (out_entry) *out_entry = &it->second;
                return it->second.tex;
            }
        }

        // Snapshot dimensions & pixel bytes under Image::pixels_mu so Canvas2D::resize() / WebGL
        // readback on the engine thread never race with GL texture upload.
        int snap_w = 0, snap_h = 0;
        uint32_t snap_cv = 0;
        uint64_t snap_av = 0;
        std::vector<uint8_t> snap_px;
        {
#ifndef BRWSR_KRNL
            std::lock_guard<std::mutex> lk(img.pixels_mu);
#endif
            snap_w = img.width;
            snap_h = img.height;
            snap_cv = img.content_version.load(std::memory_order_acquire);
            snap_av = img.anim_version.load(std::memory_order_acquire);
            if (snap_w <= 0 || snap_h <= 0) return 0;
            const std::vector<uint8_t>& px = img.active_rgba();
            const size_t need_bytes = static_cast<size_t>(snap_w) * static_cast<size_t>(snap_h) * 4u;
            if (px.size() < need_bytes) return 0;
            if (has_filter) {
                const uint32_t params = inv_q | (gs_q << 8) | (br_q << 16);
                FilteredTexKey key{img.image_id, snap_w, snap_h, params};
                auto it = filtered_tex.find(key);
                if (it != filtered_tex.end() && it->second.w == snap_w && it->second.h == snap_h &&
                    it->second.content_version == snap_cv && it->second.anim_version == snap_av) {
                    it->second.last_used = frame_tick;
                    return it->second.tex;
                }
                snap_px.assign(px.begin(), px.begin() + static_cast<ptrdiff_t>(need_bytes));
            } else {
                snap_px.resize(need_bytes);
                size_t i = 0;
                while (i < need_bytes && px[i + 3] == 255) i += 4;
                if (i > 0) std::memcpy(snap_px.data(), px.data(), i);
                for (; i < need_bytes; i += 4) premultiply_px(px.data() + i, snap_px.data() + i);
            }
        }

        const size_t need_bytes = static_cast<size_t>(snap_w) * static_cast<size_t>(snap_h) * 4u;
        if (has_filter) {
            const uint32_t params = inv_q | (gs_q << 8) | (br_q << 16);
            FilteredTexKey key{img.image_id, snap_w, snap_h, params};
            auto it = filtered_tex.find(key);
            GLuint reuse_id = 0;
            if (it != filtered_tex.end()) {
                if (it->second.w == snap_w && it->second.h == snap_h && it->second.tex != 0) {
                    reuse_id = it->second.tex;
                } else {
                    if (it->second.tex != 0) glDeleteTextures(1, &it->second.tex);
                    filtered_tex.erase(it);
                }
            }
            if (reuse_id == 0 && filtered_tex.size() >= kMaxFilteredTex) {
                auto victim = filtered_tex.begin();
                for (auto fit = filtered_tex.begin(); fit != filtered_tex.end(); ++fit) {
                    if (fit->second.last_used < victim->second.last_used) victim = fit;
                }
                if (victim->second.tex != 0) glDeleteTextures(1, &victim->second.tex);
                filtered_tex.erase(victim);
            }

            std::vector<uint8_t> tmp(need_bytes);
            const float inv = static_cast<float>(inv_q) / 255.0f;
            const float g = static_cast<float>(gs_q) / 255.0f;
            const float br = static_cast<float>(br_q) * 0.01f;
            for (size_t i = 0; i + 3 < need_bytes; i += 4) {
                float rr = static_cast<float>(snap_px[i + 0]);
                float gg = static_cast<float>(snap_px[i + 1]);
                float bb = static_cast<float>(snap_px[i + 2]);
                if (inv_q > 0u) {
                    rr += (255.0f - 2.0f * rr) * inv;
                    gg += (255.0f - 2.0f * gg) * inv;
                    bb += (255.0f - 2.0f * bb) * inv;
                }
                if (gs_q > 0u) {
                    float lum = 0.2126f * rr + 0.7152f * gg + 0.0722f * bb;
                    rr += (lum - rr) * g;
                    gg += (lum - gg) * g;
                    bb += (lum - bb) * g;
                }
                if (br_q != 100u) {
                    rr *= br;
                    gg *= br;
                    bb *= br;
                }
                const uint8_t s[4] = {clamp_u8(rr), clamp_u8(gg), clamp_u8(bb), snap_px[i + 3]};
                premultiply_px(s, tmp.data() + i);
            }
            if (reuse_id != 0) {
                glBindTexture(GL_TEXTURE_2D, reuse_id);
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, snap_w, snap_h,
                                GL_RGBA, GL_UNSIGNED_BYTE, tmp.data());
                if (gpu_accel.available()) gpu_accel.invalidate_tex0();
                filtered_tex[key] = {reuse_id, snap_w, snap_h, snap_cv, snap_av, frame_tick};
                return reuse_id;
            }
            GLuint id = 0;
            glGenTextures(1, &id);
            glBindTexture(GL_TEXTURE_2D, id);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, kClampToEdge);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, kClampToEdge);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, snap_w, snap_h, 0,
                         GL_RGBA, GL_UNSIGNED_BYTE, tmp.data());
            if (gpu_accel.available()) gpu_accel.invalidate_tex0();
            filtered_tex[key] = {id, snap_w, snap_h, snap_cv, snap_av, frame_tick};
            return id;
        }

        ImageTexEntry& entry = image_tex[img.image_id];
        if (entry.tex != 0 && entry.w == snap_w && entry.h == snap_h) {
            glBindTexture(GL_TEXTURE_2D, entry.tex);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, snap_w, snap_h,
                            GL_RGBA, GL_UNSIGNED_BYTE, snap_px.data());
        } else {
            if (entry.tex == 0) {
                glGenTextures(1, &entry.tex);
            }
            glBindTexture(GL_TEXTURE_2D, entry.tex);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, kClampToEdge);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, kClampToEdge);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, snap_w, snap_h, 0,
                         GL_RGBA, GL_UNSIGNED_BYTE, snap_px.data());
            entry.w = snap_w;
            entry.h = snap_h;
        }
        entry.content_version = snap_cv;
        entry.anim_version = snap_av;
        entry.mip_version = 0;
        entry.last_used = frame_tick;
        if (gpu_accel.available()) gpu_accel.invalidate_tex0();
        if (out_entry) *out_entry = &entry;
        return entry.tex;
    }

    // Selects filtering and wrapping of an image texture. Mip levels follow ImageSampler::level_for.
    void set_image_sampling(GLuint tex, bool mip, bool gen_mip, bool repeat_x, bool repeat_y) {
        if (gpu_accel.available()) gpu_accel.flush();
        else batch.flush();
        glBindTexture(GL_TEXTURE_2D, tex);
        if (gen_mip) gpu_accel.generate_mipmap();
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, mip ? kLinearMipmapNearest : GL_LINEAR);
        if (mip) glTexParameterf(GL_TEXTURE_2D, kTextureLodBias, -0.5f);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, repeat_x ? GL_REPEAT : kClampToEdge);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, repeat_y ? GL_REPEAT : kClampToEdge);
        if (gpu_accel.available()) gpu_accel.invalidate_tex0();
    }

    void begin_frame(Color clear_color, int vw, int vh) {
        glViewport(0, 0, vw, vh);
        glDisable(GL_SCISSOR_TEST);
        glClearColor(clear_color.r / 255.0f, clear_color.g / 255.0f, clear_color.b / 255.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);

        if (gpu_accel.available()) {
            gpu_accel.begin_frame(vw, vh, false);
            return;
        }

        glDisable(GL_DEPTH_TEST);
        glDisable(GL_CULL_FACE);
        glDisable(GL_LIGHTING);
        glEnable(GL_BLEND);
        glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);

        glMatrixMode(GL_PROJECTION);
        glLoadIdentity();
        glOrtho(0.0, static_cast<double>(vw), static_cast<double>(vh), 0.0, -1.0, 1.0);
        glMatrixMode(GL_MODELVIEW);
        glLoadIdentity();

        batch.verts.clear();
        batch.cur_tex = 0;
    }

    void end_frame() {
        if (gpu_accel.available()) {
            gpu_accel.end_frame();
            glDisable(GL_STENCIL_TEST);
            glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
            glStencilMask(0xFF);
            return;
        }
        batch.flush();
        glDisableClientState(GL_VERTEX_ARRAY);
        glDisableClientState(GL_COLOR_ARRAY);
        glDisableClientState(GL_TEXTURE_COORD_ARRAY);
        glDisable(GL_TEXTURE_2D);
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_STENCIL_TEST);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glStencilMask(0xFF);
        batch.cur_tex = 0;
    }

    void apply_scissor(const Rect& c, int vw, int vh) {
        if (gpu_accel.available()) {
            gpu_accel.set_scissor(c);
            return;
        }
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
                     float shift_y, Rect initial_clip, int vw, int vh,
                     const float* base_xform = nullptr) {
        if (cmds.empty() || initial_clip.empty()) return;
        const bool use_gpu = gpu_accel.available();

        // Pre-populate glyph atlas ONLY for visible Text commands intersecting initial_clip +- 48px
        const float pre_y0 = initial_clip.y - 48.0f;
        const float pre_y1 = initial_clip.y + initial_clip.h + 48.0f;
        int pre_xform = 0;
        for (const auto& cmd : cmds) {
            if (cmd.op == DrawOp::PushTransform) { ++pre_xform; continue; }
            if (cmd.op == DrawOp::PopTransform) { if (pre_xform > 0) --pre_xform; continue; }
            if (cmd.op != DrawOp::Text) continue;
            if (pre_xform == 0 && !base_xform) {
                float cy0 = cmd.rect.y + shift_y;
                float cy1 = cy0 + cmd.rect.h;
                if (cy1 < pre_y0 || cy0 > pre_y1) continue;
            }
            utf8::decode(cmd.text.data(), cmd.text.size(), [&](uint32_t cp) {
                if (cp == utf8::kInvalid) cp = utf8::kReplacement;
                get_glyph(fonts, cp, cmd.font_family, cmd.font_size, cmd.font_weight, cmd.font_italic,
                          cmd.font_families.get());
            });
        }
        flush_atlas();

        struct StencilShape {
            Rect rect;
            CornerRadii radii{};
            std::shared_ptr<const ClipGeo> geo;
            float shift_y = 0.0f;
        };
        std::vector<Rect> clips;
        std::vector<bool> clip_is_rounded;
        std::vector<StencilShape> rclip_shapes;
        std::vector<std::array<float, 6>> doc_xforms;
        int stencil_depth = 0;
        clips.push_back(initial_clip);
        clip_is_rounded.push_back(false);

        bool has_eff_xform = false;
        float eff_xform[6] = {1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f};

        auto sync_xform = [&]() {
            if (doc_xforms.empty() && !base_xform) {
                has_eff_xform = false;
                eff_xform[0] = 1.0f; eff_xform[1] = 0.0f;
                eff_xform[2] = 0.0f; eff_xform[3] = 1.0f;
                eff_xform[4] = 0.0f; eff_xform[5] = 0.0f;
                if (use_gpu) gpu_accel.clear_transform();
                else batch.clear_transform();
                return;
            }
            has_eff_xform = true;
            if (doc_xforms.empty()) {
                for (int k = 0; k < 6; ++k) eff_xform[k] = base_xform[k];
            } else {
                const auto& m = doc_xforms.back();
                float m_gl[6] = {
                    m[0], m[1], m[2], m[3],
                    m[4] - m[2] * shift_y,
                    m[5] + shift_y - m[3] * shift_y
                };
                if (base_xform) ComputedStyle::mul_affine(base_xform, m_gl, eff_xform);
                else for (int k = 0; k < 6; ++k) eff_xform[k] = m_gl[k];
            }
            if (use_gpu) gpu_accel.set_transform_2d(eff_xform);
            else batch.set_transform(eff_xform);
        };

        sync_xform();
        apply_scissor(clips.back(), vw, vh);

        auto map_eff_pt = [&](float& x, float& y) {
            if (!has_eff_xform) return;
            float nx = eff_xform[0] * x + eff_xform[2] * y + eff_xform[4];
            float ny = eff_xform[1] * x + eff_xform[3] * y + eff_xform[5];
            x = nx; y = ny;
        };

        auto transform_aabb = [&](const Rect& r) -> Rect {
            if (!has_eff_xform) return r;
            float xs[2] = {r.x, r.x + r.w};
            float ys[2] = {r.y, r.y + r.h};
            float min_x = 0, min_y = 0, max_x = 0, max_y = 0;
            bool first = true;
            for (int ix = 0; ix < 2; ++ix) {
                for (int iy = 0; iy < 2; ++iy) {
                    float px = xs[ix], py = ys[iy];
                    map_eff_pt(px, py);
                    if (first) { min_x = max_x = px; min_y = max_y = py; first = false; }
                    else {
                        min_x = std::min(min_x, px); min_y = std::min(min_y, py);
                        max_x = std::max(max_x, px); max_y = std::max(max_y, py);
                    }
                }
            }
            return {min_x, min_y, std::max(0.0f, max_x - min_x), std::max(0.0f, max_y - min_y)};
        };

        auto rect_visible_y = [&](const Rect& r, const Rect& clip, float pad = 0.0f) -> bool {
            Rect bb = transform_aabb({r.x - pad, r.y - pad, r.w + pad * 2.0f, r.h + pad * 2.0f});
            return !(bb.y + bb.h <= clip.y || bb.y >= clip.y + clip.h);
        };

        auto draw_stencil_mask = [&](const Rect& sr, CornerRadii radii, const std::shared_ptr<const ClipGeo>& geo, float sy) {
            const std::vector<std::pair<float, float>>* pre_tris =
                (geo && geo->shape == ClipShape::Polygon && geo->poly.size() >= 3)
                    ? &get_polygon_tris(*geo)
                    : nullptr;
            if (use_gpu) {
                tri_scratch.clear();
                if (geo) emit_clip_geo_tris(tri_scratch, *geo, sy, pre_tris);
                else emit_rounded_rect_tris(tri_scratch, sr, radii);
                if (tri_scratch.size() >= 6) {
                    gpu_accel.draw_solid_triangles(tri_scratch.data(), tri_scratch.size() / 2, Color::white(), 1.0f);
                }
                gpu_accel.flush();
            } else {
                if (geo) batch.push_clip_geo(*geo, sy, pre_tris);
                else batch.push_rounded_rect(sr, radii, 255, 255, 255, 255);
                batch.flush();
            }
        };

        const bool has_layers = std::any_of(cmds.begin(), cmds.end(), [](const DrawCmd& c) { return c.op == DrawOp::PushLayer; });
        const DisplayIndex index = has_layers ? DisplayIndex(cmds) : DisplayIndex();
        for (size_t ci = 0; ci < cmds.size(); ++ci) {
            const DrawCmd& cmd = cmds[ci];
            switch (cmd.op) {
            case DrawOp::PopLayer:
                break;
            case DrawOp::PushLayer: {
                const GroupInfo& g = *index.group_at(ci);
                const Rect& clip = clips.back();
                const size_t push = ci;
                ci = g.end;
                if (clip.empty() || g.content.empty() || !cmd.layer || cmd.layer->opacity <= 0.0f) break;
                // Resolution of the texture: the largest stretch of the transform in effect.
                const float* m = eff_xform;
                const float scale = std::max(std::hypot(m[0], m[1]), std::hypot(m[2], m[3]));
                const float det = m[0] * m[3] - m[1] * m[2];
                if (!(scale > 1e-4f) || !(std::fabs(det) > 1e-9f)) break;
                const float inv[6] = {m[3] / det, -m[1] / det, -m[2] / det, m[0] / det,
                                      (m[2] * m[5] - m[3] * m[4]) / det, (m[1] * m[4] - m[0] * m[5]) / det};
                Rect visible = rect_transform(inv, clip);
                visible.y -= shift_y;
                const LayerTex* lt = ensure_layer_tex(cmds, index, push, fonts, scale, visible, vw, vh);
                if (!lt) break;
                const float is = 1.0f / scale;
                Rect r{static_cast<float>(lt->x) * is, static_cast<float>(lt->y) * is + shift_y,
                       static_cast<float>(lt->w) * is, static_cast<float>(lt->h) * is};
                const bool aligned = std::fabs(m[1]) < 1e-6f && std::fabs(m[2]) < 1e-6f && m[0] > 0.0f &&
                                     std::fabs(m[0] - m[3]) < 1e-6f * scale;
                if (aligned) { // one texel per pixel
                    r = {std::round(r.x * scale + m[4]), std::round(r.y * scale + m[5]),
                         static_cast<float>(lt->w), static_cast<float>(lt->h)};
                }
                if (use_gpu) {
                    if (aligned) { gpu_accel.flush(); gpu_accel.clear_transform(); }
                    if (cmd.layer->blend == BlendMode::Normal ||
                        !gpu_accel.draw_blended_quad(lt->tex, r, cmd.layer->opacity, cmd.layer->blend)) {
                        gpu_accel.draw_textured_quad(lt->tex, r, 0.0f, 0.0f, 1.0f, 1.0f, Color::white(), cmd.layer->opacity);
                    }
                    gpu_accel.flush();
                } else {
                    if (aligned) { batch.flush(); batch.clear_transform(); }
                    batch.set_tex(lt->tex);
                    batch.push_quad(r.x, r.y, r.x + r.w, r.y + r.h, 0.0f, 0.0f, 1.0f, 1.0f, 255, 255, 255,
                                    clamp_u8(255.0f * cmd.layer->opacity));
                    batch.flush();
                }
                if (aligned) sync_xform();
                break;
            }
            case DrawOp::PushTransform: {
                std::array<float, 6> next;
                if (doc_xforms.empty()) {
                    for (int k = 0; k < 6; ++k) next[k] = cmd.transform[k];
                } else {
                    ComputedStyle::mul_affine(doc_xforms.back().data(), cmd.transform, next.data());
                }
                doc_xforms.push_back(next);
                sync_xform();
                break;
            }
            case DrawOp::PopTransform:
                if (!doc_xforms.empty()) doc_xforms.pop_back();
                sync_xform();
                break;
            case DrawOp::PushClip: {
                Rect shifted{cmd.rect.x, cmd.rect.y + shift_y, cmd.rect.w, cmd.rect.h};
                Rect sc_rect = transform_aabb(shifted);
                const Rect& p = clips.back();
                float x0 = std::max(p.x, sc_rect.x);
                float y0 = std::max(p.y, sc_rect.y);
                float x1 = std::min(p.x + p.w, sc_rect.x + sc_rect.w);
                float y1 = std::min(p.y + p.h, sc_rect.y + sc_rect.h);
                clips.push_back({x0, y0, std::max(0.0f, x1 - x0), std::max(0.0f, y1 - y0)});
                apply_scissor(clips.back(), vw, vh);
                const CornerRadii cr = fit_radii(cmd.effective_radii(), shifted.w, shifted.h);
                const bool use_stencil = (stencil_bits > 0 && !clips.back().empty() && stencil_depth < 250 &&
                                          (cmd.clip_geo != nullptr || cr.max_radius() >= 0.75f));
                if (use_stencil) {
                    if (use_gpu) gpu_accel.flush();
                    else batch.flush();
                    if (stencil_depth == 0) {
                        glEnable(GL_STENCIL_TEST);
                        glStencilMask(0xFF);
                        glClearStencil(0);
                        glClear(GL_STENCIL_BUFFER_BIT);
                    }
                    glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
                    glStencilMask(0xFF);
                    glStencilFunc(GL_EQUAL, stencil_depth, 0xFF);
                    glStencilOp(GL_KEEP, GL_KEEP, GL_INCR);
                    draw_stencil_mask(shifted, cr, cmd.clip_geo, shift_y);
                    ++stencil_depth;
                    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
                    glStencilMask(0x00);
                    glStencilFunc(GL_EQUAL, stencil_depth, 0xFF);
                    glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
                    clip_is_rounded.push_back(true);
                    rclip_shapes.push_back({shifted, cr, cmd.clip_geo, shift_y});
                } else {
                    clip_is_rounded.push_back(false);
                }
                break;
            }
            case DrawOp::PopClip:
                if (clips.size() > 1) {
                    if (clip_is_rounded.back()) {
                        if (use_gpu) gpu_accel.flush();
                        else batch.flush();
                        StencilShape ss = std::move(rclip_shapes.back());
                        rclip_shapes.pop_back();
                        --stencil_depth;
                        if (stencil_depth == 0) {
                            glDisable(GL_STENCIL_TEST);
                            glStencilMask(0xFF);
                        } else {
                            glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
                            glStencilMask(0xFF);
                            glStencilFunc(GL_EQUAL, stencil_depth + 1, 0xFF);
                            glStencilOp(GL_KEEP, GL_KEEP, GL_DECR);
                            draw_stencil_mask(ss.rect, ss.radii, ss.geo, ss.shift_y);
                            glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
                            glStencilMask(0x00);
                            glStencilFunc(GL_EQUAL, stencil_depth, 0xFF);
                            glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
                        }
                    }
                    clip_is_rounded.pop_back();
                    clips.pop_back();
                    apply_scissor(clips.back(), vw, vh);
                }
                break;
            case DrawOp::BackdropBlur: {
                const Rect& clip = clips.back();
                if (clip.empty() || cmd.blur <= 0.1f) break;
                Rect r{cmd.rect.x, cmd.rect.y + shift_y, cmd.rect.w, cmd.rect.h};
                if (!rect_visible_y(r, clip)) break;
                if (use_gpu) {
                    Rect screen_r = has_eff_xform ? transform_aabb(r) : r;
                    gpu_accel.draw_backdrop_blur(screen_r, cmd.blur, cmd.effective_radii(), cmd.opacity);
                }
                break;
            }
            case DrawOp::ShadowRect: {
                const Rect& clip = clips.back();
                if (clip.empty()) break;
                Rect r{cmd.rect.x, cmd.rect.y + shift_y, cmd.rect.w, cmd.rect.h};
                if (cmd.shadow_inset) {
                    if (r.empty() || !rect_visible_y(r, clip) ||
                        static_cast<float>(cmd.color.a) * cmd.opacity < 0.5f) break;
                    if (use_gpu) {
                        gpu_accel.draw_sdf_shadow(r, cmd.color, std::max(0.0f, cmd.blur), cmd.shadow_spread,
                                                  cmd.effective_radii(), true, cmd.opacity,
                                                  cmd.shadow_dx, cmd.shadow_dy);
                        break;
                    }
                    // Legacy non-GPU GL fallback: stepped inner shadow bands clipped inside `r`
                    const float blur = std::max(1.0f, cmd.blur);
                    const float band_t = std::max(0.0f, cmd.shadow_spread + cmd.shadow_dy + blur * 0.5f);
                    const float band_b = std::max(0.0f, cmd.shadow_spread - cmd.shadow_dy + blur * 0.5f);
                    const float band_l = std::max(0.0f, cmd.shadow_spread + cmd.shadow_dx + blur * 0.5f);
                    const float band_r = std::max(0.0f, cmd.shadow_spread - cmd.shadow_dx + blur * 0.5f);
                    for (int step = 3; step >= 1; --step) {
                        const float f = static_cast<float>(step) / 3.0f;
                        const uint8_t a = clamp_u8(static_cast<float>(cmd.color.a) * cmd.opacity * (0.28f / static_cast<float>(step)));
                        const float bt = std::min(r.h, band_t * f);
                        const float bb = std::min(r.h, band_b * f);
                        const float bl = std::min(r.w, band_l * f);
                        const float br = std::min(r.w, band_r * f);
                        if (bt > 0.25f) batch.push_rounded_rect({r.x, r.y, r.w, bt}, 0.0f, cmd.color.r, cmd.color.g, cmd.color.b, a);
                        if (bb > 0.25f) batch.push_rounded_rect({r.x, r.y + r.h - bb, r.w, bb}, 0.0f, cmd.color.r, cmd.color.g, cmd.color.b, a);
                        if (bl > 0.25f) batch.push_rounded_rect({r.x, r.y, bl, r.h}, 0.0f, cmd.color.r, cmd.color.g, cmd.color.b, a);
                        if (br > 0.25f) batch.push_rounded_rect({r.x + r.w - br, r.y, br, r.h}, 0.0f, cmd.color.r, cmd.color.g, cmd.color.b, a);
                    }
                    break;
                }
                float blur = std::max(2.0f, cmd.blur);
                if (!rect_visible_y(r, clip, blur) ||
                    !shadow_visible(r.w, r.h, blur, static_cast<float>(cmd.color.a) * cmd.opacity)) break;
                const CornerRadii cr = cmd.effective_radii();
                if (use_gpu) {
                    gpu_accel.draw_sdf_shadow(r, cmd.color, blur, 0.0f,
                                              cr, false, cmd.opacity);
                    break;
                }
                for (int step = 3; step >= 1; --step) {
                    float grow = blur * (static_cast<float>(step) / 3.0f);
                    Rect sr{r.x - grow, r.y - grow, r.w + grow * 2.0f, r.h + grow * 2.0f};
                    uint8_t a = clamp_u8(static_cast<float>(cmd.color.a) * cmd.opacity *
                                         (0.28f / static_cast<float>(step)));
                    CornerRadii gr{cr.tl + grow * 0.5f, cr.tr + grow * 0.5f,
                                   cr.br + grow * 0.5f, cr.bl + grow * 0.5f};
                    batch.push_rounded_rect(sr, gr,
                                            cmd.color.r, cmd.color.g, cmd.color.b, a);
                }
                break;
            }
            case DrawOp::FillRect: {
                const Rect& clip = clips.back();
                if (clip.empty()) break;
                Rect r{cmd.rect.x, cmd.rect.y + shift_y, cmd.rect.w, cmd.rect.h};
                if (!rect_visible_y(r, clip)) break;
                const CornerRadii cr = cmd.effective_radii();
                if (use_gpu) {
                    if (cr.max_radius() >= 0.75f) {
                        gpu_accel.draw_sdf_rect(r, cmd.color, cr, cmd.opacity);
                    } else {
                        gpu_accel.draw_solid_quad(r, cmd.color, cmd.opacity);
                    }
                    break;
                }
                uint8_t a = clamp_u8(static_cast<float>(cmd.color.a) * cmd.opacity);
                batch.push_rounded_rect(r, cr, cmd.color.r, cmd.color.g, cmd.color.b, a);
                break;
            }
            case DrawOp::Gradient: {
                const Rect& clip = clips.back();
                if (clip.empty() || !cmd.gradient || cmd.gradient->stop_count <= 0) break;
                Rect r{cmd.rect.x, cmd.rect.y + shift_y, cmd.rect.w, cmd.rect.h};
                if (!rect_visible_y(r, clip)) break;
                const CornerRadii cr = cmd.effective_radii();
                if (use_gpu) {
                    GpuGradientParams gp = *cmd.gradient;
                    gp.radii = cr;
                    gp.opacity = cmd.opacity;
                    gpu_accel.draw_gradient(r, gp);
                    break;
                }
                GLuint gtex = ensure_fallback_gradient_tex(*cmd.gradient, r.w, r.h);
                uint8_t a = clamp_u8(255.0f * cmd.opacity);
                batch.set_tex(gtex);
                if (cr.max_radius() >= 0.75f) {
                    batch.push_rounded_textured_rect(r, cr, 0.0f, 0.0f, 1.0f, 1.0f, 255, 255, 255, a);
                } else {
                    batch.push_quad(r.x, r.y, r.x + r.w, r.y + r.h, 0.0f, 0.0f, 1.0f, 1.0f, 255, 255, 255, a);
                }
                break;
            }
            case DrawOp::BorderRect: {
                const Rect& clip = clips.back();
                if (clip.empty() || cmd.border_style == BorderStyle::None) break;
                Rect r{cmd.rect.x, cmd.rect.y + shift_y, cmd.rect.w, cmd.rect.h};
                if (!rect_visible_y(r, clip)) break;
                const bool vis_t = (cmd.bt > 0.0f && !cmd.ct.transparent());
                const bool vis_r = (cmd.br > 0.0f && !cmd.cr.transparent());
                const bool vis_b = (cmd.bb > 0.0f && !cmd.cb.transparent());
                const bool vis_l = (cmd.bl > 0.0f && !cmd.cl.transparent());
                if (!vis_t && !vis_r && !vis_b && !vis_l) break;
                const bool same_col = (cmd.ct.r == cmd.cr.r && cmd.ct.g == cmd.cr.g && cmd.ct.b == cmd.cr.b && cmd.ct.a == cmd.cr.a &&
                                       cmd.ct.r == cmd.cb.r && cmd.ct.g == cmd.cb.g && cmd.ct.b == cmd.cb.b && cmd.ct.a == cmd.cb.a &&
                                       cmd.ct.r == cmd.cl.r && cmd.ct.g == cmd.cl.g && cmd.ct.b == cmd.cl.b && cmd.ct.a == cmd.cl.a);
                const bool uniform_4 = vis_t && vis_r && vis_b && vis_l && same_col &&
                                       std::fabs(cmd.bt - cmd.br) < 0.25f &&
                                       std::fabs(cmd.bt - cmd.bb) < 0.25f &&
                                       std::fabs(cmd.bt - cmd.bl) < 0.25f;
                float bw = std::max({vis_t ? cmd.bt : 0.0f, vis_r ? cmd.br : 0.0f,
                                     vis_b ? cmd.bb : 0.0f, vis_l ? cmd.bl : 0.0f});
                const CornerRadii cr = cmd.effective_radii();
                if (cr.max_radius() >= 0.75f && bw > 0.0f && (use_gpu || uniform_4)) {
                    if (use_gpu && cmd.border_style == BorderStyle::Solid) {
                        gpu_accel.draw_sdf_border(r, cmd.bt, cmd.br, cmd.bb, cmd.bl,
                                                  cmd.ct, cmd.cr, cmd.cb, cmd.cl,
                                                  cr, cmd.opacity);
                        break;
                    }
                    if (uniform_4) {
                        Color bc = cmd.ct;
                        uint8_t a = clamp_u8(static_cast<float>(bc.a) * cmd.opacity);
                        if (use_gpu) {
                            tri_scratch.clear();
                            emit_rounded_border_dashed_tris(tri_scratch, r, cr, bw,
                                                            cmd.border_style == BorderStyle::Dotted);
                            if (tri_scratch.size() >= 6) {
                                gpu_accel.draw_solid_triangles(tri_scratch.data(), tri_scratch.size() / 2, bc, cmd.opacity);
                            }
                        } else if (cmd.border_style == BorderStyle::Solid) {
                            batch.push_rounded_border(r, cr, bw, bc.r, bc.g, bc.b, a);
                        } else {
                            batch.push_rounded_border_dashed(r, cr, bw,
                                                             cmd.border_style == BorderStyle::Dotted,
                                                             bc.r, bc.g, bc.b, a);
                        }
                        break;
                    }
                }
                {
                    auto draw_edge = [&](Rect er, Color ec, bool horiz, float ebw) {
                        if (ebw <= 0.0f || ec.transparent()) return;
                        uint8_t a = clamp_u8(static_cast<float>(ec.a) * cmd.opacity);
                        if (a == 0) return;
                        if (cmd.border_style == BorderStyle::Solid) {
                            if (use_gpu) gpu_accel.draw_solid_quad(er, ec, cmd.opacity);
                            else batch.push_rounded_rect(er, 0.0f, ec.r, ec.g, ec.b, a);
                            return;
                        }
                        const bool dotted = (cmd.border_style == BorderStyle::Dotted);
                        const float seg = dotted ? std::max(1.5f, ebw) : std::max(4.0f, ebw * 3.0f);
                        const float step = dotted ? std::max(3.0f, ebw * 2.5f) : std::max(7.0f, ebw * 5.0f);
                        const float len = horiz ? er.w : er.h;
                        if (!std::isfinite(len) || len <= 0.0f) return;
                        float start_p = 0.0f, end_p = len;
                        if (!has_eff_xform) {
                            const float vis_lo = horiz ? (clip.x - er.x) : (clip.y - er.y);
                            const float vis_hi = horiz ? (clip.x + clip.w - er.x) : (clip.y + clip.h - er.y);
                            end_p = std::min(len, vis_hi);
                            if (end_p <= 0.0f || vis_lo >= len) return;
                            if (vis_lo > 0.0f) start_p = std::floor(vis_lo / step) * step;
                        }
                        for (float p = start_p; p < end_p; p += step) {
                            if (p + step <= p) break;
                            float d = std::min(seg, len - p);
                            Rect sr = horiz ? Rect{er.x + p, er.y, d, er.h} : Rect{er.x, er.y + p, er.w, d};
                            if (use_gpu) {
                                if (dotted && ebw * 0.5f >= 0.75f) gpu_accel.draw_sdf_rect(sr, ec, ebw * 0.5f, cmd.opacity);
                                else gpu_accel.draw_solid_quad(sr, ec, cmd.opacity);
                            } else {
                                batch.push_rounded_rect(sr, dotted ? ebw * 0.5f : 0.0f, ec.r, ec.g, ec.b, a);
                            }
                        }
                    };
                    draw_edge({r.x, r.y, r.w, cmd.bt}, cmd.ct, true, cmd.bt);
                    draw_edge({r.x, r.y + r.h - cmd.bb, r.w, cmd.bb}, cmd.cb, true, cmd.bb);
                    draw_edge({r.x, r.y, cmd.bl, r.h}, cmd.cl, false, cmd.bl);
                    draw_edge({r.x + r.w - cmd.br, r.y, cmd.br, r.h}, cmd.cr, false, cmd.br);
                }
                break;
            }
            case DrawOp::Text: {
                const Rect& clip = clips.back();
                if (clip.empty()) break;
                Rect r{cmd.rect.x, cmd.rect.y + shift_y, cmd.rect.w, cmd.rect.h};
                if (!rect_visible_y(r, clip, 4.0f)) break;
                FontMetrics fm = fonts.metrics(cmd.font_family, cmd.font_size, cmd.font_weight, cmd.font_italic,
                                               cmd.font_families.get());
                float pen_x = r.x;
                float baseline = r.y + (r.h - (fm.ascent + fm.descent)) * 0.5f + fm.ascent;

                if (use_gpu) {
                    glyph_quad_scratch.clear();
                    utf8::decode(cmd.text.data(), cmd.text.size(), [&](uint32_t cp) {
                        if (cp == utf8::kInvalid) cp = utf8::kReplacement;
                        const AtlasEntry& e = get_glyph(fonts, cp, cmd.font_family, cmd.font_size,
                                                        cmd.font_weight, cmd.font_italic,
                                                        cmd.font_families.get());
                        if (atlas_dirty) {
                            if (!glyph_quad_scratch.empty()) {
                                gpu_accel.draw_glyph_quads(atlas_tex, glyph_quad_scratch.data(),
                                                           glyph_quad_scratch.size(), atlas_r8, cmd.opacity);
                                glyph_quad_scratch.clear();
                            }
                            gpu_accel.flush();
                            flush_atlas();
                        }
                        if (e.w > 0 && e.h > 0) {
                            float gx = std::round(pen_x) + static_cast<float>(e.bx);
                            float gy = std::round(baseline) - static_cast<float>(e.by);
                            glyph_quad_scratch.push_back({
                                gx, gy, gx + static_cast<float>(e.w), gy + static_cast<float>(e.h),
                                e.u0, e.v0, e.u1, e.v1, cmd.color
                            });
                        }
                        pen_x += e.adv + cmd.letter_spacing;
                    });
                    if (!glyph_quad_scratch.empty()) {
                        gpu_accel.draw_glyph_quads(atlas_tex, glyph_quad_scratch.data(),
                                                   glyph_quad_scratch.size(), atlas_r8, cmd.opacity);
                    }
                    if (cmd.underline) {
                        gpu_accel.draw_solid_quad({r.x, baseline + 2.0f, pen_x - r.x, 1.0f}, cmd.color, cmd.opacity);
                    }
                    if (cmd.line_through) {
                        gpu_accel.draw_solid_quad({r.x, baseline - fm.ascent * 0.35f, pen_x - r.x, 1.0f}, cmd.color, cmd.opacity);
                    }
                    break;
                }

                uint8_t a = clamp_u8(static_cast<float>(cmd.color.a) * cmd.opacity);
                batch.set_tex(atlas_tex);
                utf8::decode(cmd.text.data(), cmd.text.size(), [&](uint32_t cp) {
                    if (cp == utf8::kInvalid) cp = utf8::kReplacement;
                    const AtlasEntry& e = get_glyph(fonts, cp, cmd.font_family, cmd.font_size,
                                                    cmd.font_weight, cmd.font_italic,
                                                    cmd.font_families.get());
                    if (atlas_dirty) {
                        batch.flush();
                        flush_atlas();
                        batch.set_tex(atlas_tex);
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
                if (!rect_visible_y(r, clip)) break;
                if (!cmd.image) break;
                if (cmd.image->has_deferred_svg.load(std::memory_order_acquire)) {
                    materialize_deferred_svg(*cmd.image, &fonts);
                }
                int img_w = 0, img_h = 0;
                {
#ifndef BRWSR_KRNL
                    std::lock_guard<std::mutex> lk(cmd.image->pixels_mu);
#endif
                    if (!cmd.image->valid_unlocked()) break;
                    img_w = cmd.image->width;
                    img_h = cmd.image->height;
                }
                const ImagePlacement pl = place_image(
                    cmd, {cmd.tile.x, cmd.tile.y + shift_y, cmd.tile.w, cmd.tile.h}, r);
                if (pl.area.empty() || pl.cell.empty()) break;
                r = pl.area;
                const float du = (pl.u1 - pl.u0) / pl.cell.w, dv = (pl.v1 - pl.v0) / pl.cell.h;
                const float u0 = pl.u0 + (r.x - pl.cell.x) * du, u1 = u0 + r.w * du;
                const float v0 = pl.v0 + (r.y - pl.cell.y) * dv, v1 = v0 + r.h * dv;
                const float px_scale = has_eff_xform
                    ? std::max(1e-6f, std::sqrt(std::fabs(eff_xform[0] * eff_xform[3] - eff_xform[1] * eff_xform[2]))) : 1.0f;
                const float src_per_dst = std::max(du * static_cast<float>(img_w),
                                                   dv * static_cast<float>(img_h)) / px_scale;
                const bool mip = use_gpu && gpu_accel.has_mipmaps() && ImageSampler::level_for(src_per_dst) > 0;
                const bool special = mip || cmd.repeat_x || cmd.repeat_y;
                const bool has_css_filter = (cmd.filter_invert > 0.005f ||
                                             cmd.filter_grayscale > 0.005f ||
                                             std::fabs(cmd.filter_brightness - 1.0f) > 0.005f);
                const CornerRadii cr = cmd.effective_radii();
                if (use_gpu) {
                    ImageTexEntry* tex_entry = nullptr;
                    GLuint base_tex = ensure_image_tex(*cmd.image, 0.0f, 0.0f, 1.0f, &tex_entry);
                    if (base_tex == 0) break;
                    if (special && tex_entry) {
                        const uint64_t sync_key = (static_cast<uint64_t>(tex_entry->content_version) << 32) ^ tex_entry->anim_version;
                        const uint64_t want = sync_key + 1u;
                        set_image_sampling(base_tex, mip, mip && tex_entry->mip_version != want,
                                           cmd.repeat_x, cmd.repeat_y);
                        if (mip) tex_entry->mip_version = want;
                    }
                    if (!has_css_filter && cr.max_radius() < 0.75f) {
                        gpu_accel.draw_textured_quad(base_tex, r, u0, v0, u1, v1, Color::white(), cmd.opacity);
                    } else {
                        GpuTextureQuadParams qp;
                        qp.tex_id = base_tex;
                        qp.dst_rect = r;
                        qp.u0 = u0; qp.v0 = v0; qp.u1 = u1; qp.v1 = v1;
                        qp.opacity = cmd.opacity;
                        qp.premultiplied = true;
                        qp.radii = cr;
                        qp.filter.invert = cmd.filter_invert;
                        qp.filter.grayscale = cmd.filter_grayscale;
                        qp.filter.brightness = cmd.filter_brightness;
                        gpu_accel.draw_gpu_texture_quad(qp);
                    }
                    if (special) set_image_sampling(base_tex, false, false, false, false);
                    break;
                }
                GLuint tex = ensure_image_tex(*cmd.image, cmd.filter_invert,
                                              cmd.filter_grayscale, cmd.filter_brightness);
                if (tex == 0) break;
                if (special) set_image_sampling(tex, false, false, cmd.repeat_x, cmd.repeat_y);
                uint8_t a = clamp_u8(255.0f * cmd.opacity);
                batch.set_tex(tex);
                if (cr.max_radius() >= 0.75f) {
                    batch.push_rounded_textured_rect(r, cr, u0, v0, u1, v1, 255, 255, 255, a);
                } else {
                    batch.push_quad(r.x, r.y, r.x + r.w, r.y + r.h, u0, v0, u1, v1, 255, 255, 255, a);
                }
                if (special) set_image_sampling(tex, false, false, false, false);
                break;
            }
            }
        }
        if (use_gpu) {
            gpu_accel.flush();
            gpu_accel.clear_transform();
        } else {
            batch.flush();
            batch.clear_transform();
        }
        if (stencil_depth > 0) {
            glDisable(GL_STENCIL_TEST);
            glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
            glStencilMask(0xFF);
        }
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
    glGetIntegerv(GL_STENCIL_BITS, &_impl->stencil_bits);
    _impl->gpu_accel.init();
    _impl->atlas_r8 = _impl->gpu_accel.available();
    // Defer glyph atlas memory & GL texture allocation until first text draw
    _impl->batch.verts.reserve(4096);
    _impl->glyph_quad_scratch.reserve(256);
    _impl->ready = true;
    return true;
#else
    return false;
#endif
}

void GlRenderer::shutdown() {
#ifdef BRWSR_HAS_GL
    if (_impl->ready) {
        _impl->gpu_accel.shutdown();
        _impl->reclaim_retired_textures();
        if (_impl->atlas_tex) {
            glDeleteTextures(1, &_impl->atlas_tex);
            _impl->atlas_tex = 0;
        }
        _impl->atlas_allocated = false;
        _impl->atlas_r8 = false;
        _impl->clear_filtered_textures();
        _impl->poly_tri_cache.clear();
        _impl->glyphs.clear();
        _impl->atlas_pixels.clear();
        _impl->glyph_quad_scratch.clear();
        _impl->tri_scratch.clear();
        _impl->batch.verts.clear();
    }
#endif
    _impl->ready = false;
}

void GlRenderer::render(const DisplayList& dl, FontEngine& fonts, int vw, int vh) {
#ifdef BRWSR_HAS_GL
    if (vw <= 0 || vh <= 0) return;
    if (!_impl->ready && !init()) return;

    ++_impl->frame_tick;
    _impl->reclaim_retired_textures();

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
                              const ViewTransform& vt, int vw, int vh,
                              const std::vector<DrawCmd>* chrome_override) {
#ifdef BRWSR_HAS_GL
    if (vw <= 0 || vh <= 0) return;
    if (!_impl->ready && !init()) return;

    ++_impl->frame_tick;

    // 1. Reclaim retired GL textures (global retire queue + TileCache evictions)
    _impl->reclaim_retired_textures(&cache);

    // 2. Prepare visible + overscan tiles at steady tile_scale (zero re-rasterization during active pinch!)
    const float zoom = std::clamp(vt.zoom, 0.2f, 6.0f);
    const float tscale = std::clamp(vt.tile_scale, 0.2f, 4.0f);
    const float layout_w = (vt.layout_w > 0.0f) ? vt.layout_w : static_cast<float>(vw);
    const int tile_w = std::max(1, static_cast<int>(std::ceil(layout_w * tscale)));
    const float page_h = std::max(1.0f, static_cast<float>(vh) - vt.chrome_y);
    const float vis_css_h = page_h / zoom;
    const bool is_first_paint_top = (vt.scroll_y <= 0.5f && cache.tile_count() == 0);
    const int overscan_budget = (std::fabs(zoom - tscale) > 0.01f || is_first_paint_top) ? 0 : 1;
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

    const bool use_gpu = _impl->gpu_accel.available();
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
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, kClampToEdge);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, kClampToEdge);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, tile->width, tile->height, 0,
                         GL_RGBA, GL_UNSIGNED_BYTE, tile->rgba.data());
            if (use_gpu) _impl->gpu_accel.invalidate_tex0();
            tile->gl_tex_id = static_cast<uint32_t>(tid);
            tile->gl_tex_w = tile->width;
            tile->gl_tex_h = tile->height;
            tile->gl_dirty = false;
        } else if (tile->gl_dirty) {
            glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(tile->gl_tex_id));
            if (tile->gl_tex_w == tile->width && tile->gl_tex_h == tile->height) {
                // Orphan backing texture storage before re-upload to avoid driver pipeline stalls
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, tile->width, tile->height, 0,
                             GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, tile->width, tile->height,
                                GL_RGBA, GL_UNSIGNED_BYTE, tile->rgba.data());
            } else {
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, tile->width, tile->height, 0,
                             GL_RGBA, GL_UNSIGNED_BYTE, tile->rgba.data());
                tile->gl_tex_w = tile->width;
                tile->gl_tex_h = tile->height;
            }
            if (use_gpu) _impl->gpu_accel.invalidate_tex0();
            tile->gl_dirty = false;
        } else if (!tile->gl_damage.empty()) {
            glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(tile->gl_tex_id));
            glPixelStorei(GL_UNPACK_ROW_LENGTH, tile->width);
            for (const PixelRect& r : tile->gl_damage.rects()) {
                const size_t at = (static_cast<size_t>(r.y0) * static_cast<size_t>(tile->width) + static_cast<size_t>(r.x0)) * 4u;
                glTexSubImage2D(GL_TEXTURE_2D, 0, r.x0, r.y0, r.x1 - r.x0, r.y1 - r.y0,
                                GL_RGBA, GL_UNSIGNED_BYTE, tile->rgba.data() + at);
            }
            glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
            if (use_gpu) _impl->gpu_accel.invalidate_tex0();
        }
        tile->gl_damage.clear();

        if (use_gpu) {
            _impl->gpu_accel.draw_textured_quad(tile->gl_tex_id, {tx0, ty, tw, th},
                                                0.0f, 0.0f, 1.0f, 1.0f, Color::white(), 1.0f);
        } else {
            _impl->batch.set_tex(static_cast<GLuint>(tile->gl_tex_id));
            _impl->batch.push_quad(tx0, ty, tx0 + tw, ty + th,
                                   0.0f, 0.0f, 1.0f, 1.0f,
                                   255, 255, 255, 255);
        }
    }
    if (use_gpu) _impl->gpu_accel.flush();
    else _impl->batch.flush();

    // 5. Render position:sticky and position:fixed overlays scaled & shifted by visual viewport
    if (std::fabs(zoom - 1.0f) > 1e-3f || std::fabs(vt.scroll_x) > 0.25f ||
        std::fabs(vt.overscroll_x) > 0.25f || std::fabs(vt.overscroll_y) > 0.25f) {
        const float view_xform[6] = {
            zoom, 0.0f, 0.0f, zoom,
            vt.overscroll_x - vt.scroll_x * zoom,
            vt.chrome_y + vt.overscroll_y
        };
        for (const auto& sl : dl.sticky_layers) {
            Rect sclip = page_clip;
            if (sl.has_clip) {
                float sx0 = sl.clip_rect.x * zoom - vt.scroll_x * zoom + vt.overscroll_x;
                float sy0 = (sl.clip_rect.y - vt.scroll_y) * zoom + vt.chrome_y + vt.overscroll_y;
                float x0 = std::max(sclip.x, sx0);
                float y0 = std::max(sclip.y, sy0);
                float x1 = std::min(sclip.x + sclip.w, sx0 + sl.clip_rect.w * zoom);
                float y1 = std::min(sclip.y + sclip.h, sy0 + sl.clip_rect.h * zoom);
                sclip = {x0, y0, std::max(0.0f, x1 - x0), std::max(0.0f, y1 - y0)};
                if (sclip.empty()) continue;
            }
            float clamped_y = std::clamp(vt.scroll_y + sl.sticky_top, sl.min_y, sl.max_y);
            _impl->render_cmds(sl.cmds, fonts, clamped_y - sl.orig_y - vt.scroll_y, sclip, vw, vh, view_xform);
        }
        _impl->render_cmds(dl.fixed_cmds, fonts, 0.0f, page_clip, vw, vh, view_xform);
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
    const std::vector<DrawCmd>& chrome_list = chrome_override ? *chrome_override : dl.chrome_cmds;
    _impl->render_cmds(chrome_list, fonts, 0.0f, full_clip, vw, vh);

    _impl->end_frame();
#else
    (void)cache; (void)dl; (void)fonts;
    (void)vt; (void)vw; (void)vh; (void)chrome_override;
#endif
}

} // namespace brwsr
