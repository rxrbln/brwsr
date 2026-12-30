// GPU-accelerated OpenGL 2D compositor/renderer (batched vertex arrays + tiled GPU scroll)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/gl_renderer.h"
#include "abi/utf8.h"
#include "gfx/gl_gpu_accel.h"
#include "gfx/gl_tex_retire.h"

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

    void push_rounded_textured_rect(Rect r, float radius, float u0, float v0, float u1, float v1,
                                    uint8_t cr, uint8_t cg, uint8_t cb, uint8_t ca) {
        if (r.empty() || ca == 0) return;
        float rad = std::clamp(radius, 0.0f, std::min(r.w, r.h) * 0.5f);
        if (rad < 0.75f) {
            push_quad(r.x, r.y, r.x + r.w, r.y + r.h, u0, v0, u1, v1, cr, cg, cb, ca);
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

        auto map_u = [&](float x) { return u0 + ((x - r.x) / r.w) * (u1 - u0); };
        auto map_v = [&](float y) { return v0 + ((y - r.y) / r.h) * (v1 - v0); };
        float mx = r.x + r.w * 0.5f, my = r.y + r.h * 0.5f;
        float mu = (u0 + u1) * 0.5f, mv = (v0 + v1) * 0.5f;
        float fx = 0.0f, fy = 0.0f, fu = 0.0f, fv = 0.0f;
        float px = 0.0f, py = 0.0f, pu = 0.0f, pv = 0.0f;
        bool has_prev = false;

        for (int c = 0; c < 4; ++c) {
            for (int s = 0; s <= kSegs; ++s) {
                float a = cs[c].a0 + (kPi * 0.5f) * (static_cast<float>(s) / kSegs);
                float x = cs[c].cx + std::cos(a) * rad;
                float y = cs[c].cy + std::sin(a) * rad;
                float u = map_u(x), v = map_v(y);
                if (!has_prev) {
                    fx = x; fy = y; fu = u; fv = v;
                    has_prev = true;
                } else {
                    push_tri(mx, my, mu, mv, px, py, pu, pv, x, y, u, v, cr, cg, cb, ca);
                }
                px = x; py = y; pu = u; pv = v;
            }
        }
        push_tri(mx, my, mu, mv, px, py, pu, pv, fx, fy, fu, fv, cr, cg, cb, ca);
    }

    void push_rounded_border_dashed(Rect r, float radius, float bw, bool dotted,
                                    uint8_t cr, uint8_t cg, uint8_t cb, uint8_t ca) {
        if (r.empty() || bw <= 0.0f || ca == 0) return;
        set_tex(0);

        float rad = std::clamp(radius, 0.0f, std::min(r.w, r.h) * 0.5f);
        float irad = std::max(0.0f, rad - bw);
        Rect ir{r.x + bw, r.y + bw, std::max(0.0f, r.w - 2.0f * bw), std::max(0.0f, r.h - 2.0f * bw)};

        struct RingPt { float ox, oy, ix, iy; };
        constexpr int kSegs = 6;
        struct Corner { float ox, oy, ix, iy, a0; };
        Corner cs[4] = {
            {r.x + r.w - rad, r.y + rad,       ir.x + ir.w - irad, ir.y + irad,        -kPi * 0.5f},
            {r.x + r.w - rad, r.y + r.h - rad, ir.x + ir.w - irad, ir.y + ir.h - irad,  0.0f},
            {r.x + rad,       r.y + r.h - rad, ir.x + irad,        ir.y + ir.h - irad,  kPi * 0.5f},
            {r.x + rad,       r.y + rad,       ir.x + irad,        ir.y + irad,         kPi},
        };

        std::array<RingPt, 4 * (kSegs + 1) + 1> ring;
        size_t ring_len = 0;
        for (int c = 0; c < 4; ++c) {
            for (int s = 0; s <= kSegs; ++s) {
                float a = cs[c].a0 + (kPi * 0.5f) * (static_cast<float>(s) / kSegs);
                float ca_ = std::cos(a), sa_ = std::sin(a);
                ring[ring_len++] = {cs[c].ox + ca_ * rad, cs[c].oy + sa_ * rad,
                                    cs[c].ix + ca_ * irad, cs[c].iy + sa_ * irad};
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

uint64_t image_rgba_fingerprint(const Image& img) {
    uint64_t h = 14695981039346656037ULL;
    auto mix = [&](uint64_t v) { h ^= v; h *= 1099511628211ULL; };
    mix(static_cast<uint64_t>(img.width));
    mix(static_cast<uint64_t>(img.height));
    mix(static_cast<uint64_t>(img.rgba.size()));
    const size_t n = img.rgba.size();
    if (n >= 4) {
        const size_t samples = 8;
        const size_t step = std::max<size_t>(4, ((n - 4) / samples) & ~size_t(3));
        for (size_t i = 0, off = 0; i < samples && off + 4 <= n; ++i, off += step) {
            uint32_t px = 0;
            std::memcpy(&px, img.rgba.data() + off, 4);
            mix(px);
        }
        uint32_t tail = 0;
        std::memcpy(&tail, img.rgba.data() + n - 4, 4);
        mix(tail);
    }
    return h;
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
    std::vector<uint8_t> atlas_rgba;
    int    pen_x = 1, pen_y = 1, row_h = 0;
    bool   atlas_dirty = false;
    bool   atlas_allocated = false;
    int    atlas_dirty_y0 = kAtlasSize;
    int    atlas_dirty_y1 = 0;
    uint64_t frame_tick = 0;
    std::unordered_map<uint64_t, AtlasEntry> glyphs;
    GlBatch batch;
    GlGpuAccel gpu_accel;

    static constexpr size_t kMaxFilteredTex = 64;
    struct FilteredTexKey {
        uint32_t base_tex_id = 0;
        int      w = 0;
        int      h = 0;
        uint32_t params = 0;
        uint64_t img_tag = 0; // image pointer identity only as tiebreaker alongside fingerprint check
        bool operator==(const FilteredTexKey& o) const {
            return base_tex_id == o.base_tex_id && w == o.w && h == o.h &&
                   params == o.params && img_tag == o.img_tag;
        }
    };
    struct FilteredTexHash {
        size_t operator()(const FilteredTexKey& k) const {
            uint64_t h = static_cast<uint64_t>(k.base_tex_id) * 0x9E3779B97F4A7C15ULL;
            h ^= (static_cast<uint64_t>(k.w) << 32) | static_cast<uint32_t>(k.h);
            h *= 0xBF58476D1CE4E5B9ULL;
            h ^= (static_cast<uint64_t>(k.params) << 17) ^ k.img_tag;
            return static_cast<size_t>(h ^ (h >> 31));
        }
    };
    struct FilteredTexEntry {
        GLuint   tex = 0;
        int      w = 0;
        int      h = 0;
        uint64_t anim_version = 0;
        uint64_t fingerprint = 0;
        uint64_t last_used = 0;
    };
    std::unordered_map<FilteredTexKey, FilteredTexEntry, FilteredTexHash> filtered_tex;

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
        for (auto& kv : filtered_tex) {
            if (kv.second.tex != 0) glDeleteTextures(1, &kv.second.tex);
        }
        filtered_tex.clear();
    }

    void reclaim_retired_textures(TileCache* cache = nullptr) {
        std::vector<uint32_t> retired;
        drain_retired_gl_textures(retired);
        if (cache) cache->take_retired_gl_textures(retired);
        if (retired.empty()) return;
        for (uint32_t id : retired) {
            if (id != 0) {
                GLuint tid = static_cast<GLuint>(id);
                glDeleteTextures(1, &tid);
            }
        }
        if (!filtered_tex.empty()) {
            for (auto it = filtered_tex.begin(); it != filtered_tex.end();) {
                bool stale = false;
                if (it->first.base_tex_id != 0) {
                    for (uint32_t id : retired) {
                        if (id == it->first.base_tex_id) { stale = true; break; }
                    }
                }
                if (stale) {
                    if (it->second.tex != 0) glDeleteTextures(1, &it->second.tex);
                    it = filtered_tex.erase(it);
                } else {
                    ++it;
                }
            }
        }
    }

    void reset_atlas() {
        atlas_rgba.assign(static_cast<size_t>(kAtlasSize) * kAtlasSize * 4, 0);
        pen_x = 1; pen_y = 1; row_h = 0;
        glyphs.clear();
        atlas_dirty = true;
        atlas_dirty_y0 = 0;
        atlas_dirty_y1 = kAtlasSize;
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
            atlas_dirty_y0 = std::min(atlas_dirty_y0, pen_y);
            atlas_dirty_y1 = std::max(atlas_dirty_y1, pen_y + g.height);
            pen_x += g.width + 1;
            row_h = std::max(row_h, g.height);
            atlas_dirty = true;
        }
        return glyphs.emplace(key, e).first->second;
    }

    void flush_atlas() {
        if (!atlas_dirty) return;
        glBindTexture(GL_TEXTURE_2D, atlas_tex);
        if (!atlas_allocated) {
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, kAtlasSize, kAtlasSize, 0,
                         GL_RGBA, GL_UNSIGNED_BYTE, atlas_rgba.data());
            atlas_allocated = true;
        } else if (atlas_dirty_y1 > atlas_dirty_y0) {
            const int y0 = std::clamp(atlas_dirty_y0, 0, kAtlasSize - 1);
            const int y1 = std::clamp(atlas_dirty_y1, y0 + 1, kAtlasSize);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, y0, kAtlasSize, y1 - y0,
                            GL_RGBA, GL_UNSIGNED_BYTE,
                            atlas_rgba.data() + static_cast<size_t>(y0) * kAtlasSize * 4);
        }
        atlas_dirty = false;
        atlas_dirty_y0 = kAtlasSize;
        atlas_dirty_y1 = 0;
    }

    GLuint ensure_image_tex(Image& img, bool invert = false,
                            float grayscale = 0.0f, float brightness = 1.0f) {
        const uint32_t gs_q = static_cast<uint32_t>(clamp_u8(grayscale * 255.0f));
        const uint32_t br_q = static_cast<uint32_t>(std::clamp(static_cast<int>(std::round(brightness * 100.0f)), 0, 1000));
        const bool has_filter = invert || gs_q > 0u || br_q != 100u;
        if (has_filter) {
            const uint32_t params = (invert ? 1u : 0u) | (gs_q << 1) | (br_q << 9);
            const uint64_t fp = image_rgba_fingerprint(img);
            FilteredTexKey key{
                img.gl_tex_id,
                img.width,
                img.height,
                params,
                img.gl_tex_id != 0 ? 0u : static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&img))
            };
            auto it = filtered_tex.find(key);
            if (it != filtered_tex.end() && it->second.w == img.width && it->second.h == img.height &&
                it->second.anim_version == img.anim_version && it->second.fingerprint == fp) {
                it->second.last_used = frame_tick;
                return it->second.tex;
            }
            GLuint reuse_id = 0;
            if (it != filtered_tex.end()) {
                if (it->second.w == img.width && it->second.h == img.height && it->second.tex != 0) {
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

            std::vector<uint8_t> tmp(img.rgba.size());
            const float g = static_cast<float>(gs_q) / 255.0f;
            const float br = static_cast<float>(br_q) * 0.01f;
            for (size_t i = 0; i + 3 < img.rgba.size(); i += 4) {
                float rr = static_cast<float>(img.rgba[i + 0]);
                float gg = static_cast<float>(img.rgba[i + 1]);
                float bb = static_cast<float>(img.rgba[i + 2]);
                if (invert) { rr = 255.0f - rr; gg = 255.0f - gg; bb = 255.0f - bb; }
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
                tmp[i + 0] = clamp_u8(rr);
                tmp[i + 1] = clamp_u8(gg);
                tmp[i + 2] = clamp_u8(bb);
                tmp[i + 3] = img.rgba[i + 3];
            }
            if (reuse_id != 0) {
                glBindTexture(GL_TEXTURE_2D, reuse_id);
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, img.width, img.height,
                                GL_RGBA, GL_UNSIGNED_BYTE, tmp.data());
                filtered_tex[key] = {reuse_id, img.width, img.height, img.anim_version, fp, frame_tick};
                return reuse_id;
            }
            GLuint id = 0;
            glGenTextures(1, &id);
            glBindTexture(GL_TEXTURE_2D, id);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, img.width, img.height, 0,
                         GL_RGBA, GL_UNSIGNED_BYTE, tmp.data());
            filtered_tex[key] = {id, img.width, img.height, img.anim_version, fp, frame_tick};
            return id;
        }
        if (img.gl_tex_id != 0) {
            if (img.gl_tex_version != img.anim_version) {
                glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(img.gl_tex_id));
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, img.width, img.height,
                                GL_RGBA, GL_UNSIGNED_BYTE, img.rgba.data());
                img.gl_tex_version = img.anim_version;
            }
            return img.gl_tex_id;
        }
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
        img.gl_tex_version = img.anim_version;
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
        glDisable(GL_STENCIL_TEST);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glStencilMask(0xFF);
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
        int pre_xform = 0;
        for (const auto& cmd : cmds) {
            if (cmd.op == DrawOp::PushTransform) { ++pre_xform; continue; }
            if (cmd.op == DrawOp::PopTransform) { if (pre_xform > 0) --pre_xform; continue; }
            if (cmd.op != DrawOp::Text) continue;
            if (pre_xform == 0) {
                float cy0 = cmd.rect.y + shift_y;
                float cy1 = cy0 + cmd.rect.h;
                if (cy1 < pre_y0 || cy0 > pre_y1) continue;
            }
            utf8::decode(cmd.text.data(), cmd.text.size(), [&](uint32_t cp) {
                if (cp == utf8::kInvalid) cp = utf8::kReplacement;
                get_glyph(fonts, cp, cmd.font_family, cmd.font_size, cmd.font_weight, cmd.font_italic);
            });
        }
        flush_atlas();

        struct StencilShape {
            Rect rect;
            float radius = 0.0f;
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
        batch.clear_transform();
        apply_scissor(clips.back(), vw, vh);

        auto sync_xform = [&]() {
            if (doc_xforms.empty()) {
                batch.clear_transform();
                return;
            }
            const auto& m = doc_xforms.back();
            // Convert document-space affine m to shifted-space (y_in = y_doc + shift_y)
            float m_gl[6] = {
                m[0], m[1], m[2], m[3],
                m[4] - m[2] * shift_y,
                m[5] + shift_y - m[3] * shift_y
            };
            batch.set_transform(m_gl);
        };

        auto transform_aabb = [&](const Rect& r) -> Rect {
            if (!batch.has_xform) return r;
            float xs[2] = {r.x, r.x + r.w};
            float ys[2] = {r.y, r.y + r.h};
            float min_x = 0, min_y = 0, max_x = 0, max_y = 0;
            bool first = true;
            for (int ix = 0; ix < 2; ++ix) {
                for (int iy = 0; iy < 2; ++iy) {
                    float px = xs[ix], py = ys[iy];
                    batch.map_pt(px, py);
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

        for (const auto& cmd : cmds) {
            switch (cmd.op) {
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
                float rad = std::clamp(cmd.radius, 0.0f, std::min(shifted.w, shifted.h) * 0.5f);
                const bool use_stencil = (stencil_bits > 0 && !clips.back().empty() && stencil_depth < 250 &&
                                          (cmd.clip_geo != nullptr || rad >= 0.75f));
                if (use_stencil) {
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
                    if (cmd.clip_geo) {
                        const std::vector<std::pair<float, float>>* pre_tris =
                            (cmd.clip_geo->shape == ClipShape::Polygon && cmd.clip_geo->poly.size() >= 3)
                                ? &get_polygon_tris(*cmd.clip_geo)
                                : nullptr;
                        batch.push_clip_geo(*cmd.clip_geo, shift_y, pre_tris);
                    } else {
                        batch.push_rounded_rect(shifted, rad, 255, 255, 255, 255);
                    }
                    batch.flush();
                    ++stencil_depth;
                    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
                    glStencilMask(0x00);
                    glStencilFunc(GL_EQUAL, stencil_depth, 0xFF);
                    glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
                    clip_is_rounded.push_back(true);
                    rclip_shapes.push_back({shifted, rad, cmd.clip_geo, shift_y});
                } else {
                    clip_is_rounded.push_back(false);
                }
                break;
            }
            case DrawOp::PopClip:
                if (clips.size() > 1) {
                    if (clip_is_rounded.back()) {
                        batch.flush();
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
                            if (ss.geo) {
                                const std::vector<std::pair<float, float>>* pre_tris =
                                    (ss.geo->shape == ClipShape::Polygon && ss.geo->poly.size() >= 3)
                                        ? &get_polygon_tris(*ss.geo)
                                        : nullptr;
                                batch.push_clip_geo(*ss.geo, ss.shift_y, pre_tris);
                            } else {
                                batch.push_rounded_rect(ss.rect, ss.radius, 255, 255, 255, 255);
                            }
                            batch.flush();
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
                if (gpu_accel.available()) {
                    batch.flush();
                    gpu_accel.begin_frame(vw, vh);
                    gpu_accel.set_scissor(clip);
                    if (batch.has_xform) gpu_accel.set_transform_2d(batch.xform);
                    gpu_accel.draw_backdrop_blur(r, cmd.blur, CornerRadii::uniform(cmd.radius), cmd.opacity);
                    gpu_accel.end_frame();
                }
                break;
            }
            case DrawOp::ShadowRect: {
                const Rect& clip = clips.back();
                if (clip.empty()) break;
                Rect r{cmd.rect.x, cmd.rect.y + shift_y, cmd.rect.w, cmd.rect.h};
                float blur = std::max(2.0f, cmd.blur);
                if (!rect_visible_y(r, clip, blur)) break;
                if (gpu_accel.available() && !batch.has_xform) {
                    batch.flush();
                    gpu_accel.begin_frame(vw, vh);
                    gpu_accel.set_scissor(clip);
                    gpu_accel.draw_sdf_shadow(r, cmd.color, blur, 0.0f,
                                              CornerRadii::uniform(cmd.radius), false, cmd.opacity);
                    gpu_accel.end_frame();
                    break;
                }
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
                if (!rect_visible_y(r, clip)) break;
                if (cmd.radius >= 0.75f && gpu_accel.available() && !batch.has_xform) {
                    batch.flush();
                    gpu_accel.begin_frame(vw, vh);
                    gpu_accel.set_scissor(clip);
                    gpu_accel.draw_sdf_rect(r, cmd.color, cmd.radius, cmd.opacity);
                    gpu_accel.end_frame();
                    break;
                }
                uint8_t a = clamp_u8(static_cast<float>(cmd.color.a) * cmd.opacity);
                batch.push_rounded_rect(r, cmd.radius, cmd.color.r, cmd.color.g, cmd.color.b, a);
                break;
            }
            case DrawOp::BorderRect: {
                const Rect& clip = clips.back();
                if (clip.empty() || cmd.border_style == BorderStyle::None) break;
                Rect r{cmd.rect.x, cmd.rect.y + shift_y, cmd.rect.w, cmd.rect.h};
                if (!rect_visible_y(r, clip)) break;
                float bw = std::max({cmd.bt, cmd.br, cmd.bb, cmd.bl});
                if (cmd.radius >= 0.75f && bw > 0.0f) {
                    if (cmd.border_style == BorderStyle::Solid && gpu_accel.available() && !batch.has_xform) {
                        batch.flush();
                        gpu_accel.begin_frame(vw, vh);
                        gpu_accel.set_scissor(clip);
                        gpu_accel.draw_sdf_border(r, cmd.bt, cmd.br, cmd.bb, cmd.bl,
                                                  cmd.ct, cmd.cr, cmd.cb, cmd.cl,
                                                  CornerRadii::uniform(cmd.radius), cmd.opacity);
                        gpu_accel.end_frame();
                        break;
                    }
                    Color bc = !cmd.ct.transparent() ? cmd.ct
                             : (!cmd.cl.transparent() ? cmd.cl
                             : (!cmd.cb.transparent() ? cmd.cb : cmd.cr));
                    uint8_t a = clamp_u8(static_cast<float>(bc.a) * cmd.opacity);
                    if (cmd.border_style == BorderStyle::Solid) {
                        batch.push_rounded_border(r, cmd.radius, bw, bc.r, bc.g, bc.b, a);
                    } else {
                        batch.push_rounded_border_dashed(r, cmd.radius, bw,
                                                         cmd.border_style == BorderStyle::Dotted,
                                                         bc.r, bc.g, bc.b, a);
                    }
                } else {
                    auto draw_edge = [&](Rect er, Color ec, bool horiz, float ebw) {
                        if (ebw <= 0.0f || ec.transparent()) return;
                        uint8_t a = clamp_u8(static_cast<float>(ec.a) * cmd.opacity);
                        if (a == 0) return;
                        if (cmd.border_style == BorderStyle::Solid) {
                            batch.push_rounded_rect(er, 0.0f, ec.r, ec.g, ec.b, a);
                            return;
                        }
                        const bool dotted = (cmd.border_style == BorderStyle::Dotted);
                        const float seg = dotted ? std::max(1.5f, ebw) : std::max(4.0f, ebw * 3.0f);
                        const float step = dotted ? std::max(3.0f, ebw * 2.5f) : std::max(7.0f, ebw * 5.0f);
                        const float len = horiz ? er.w : er.h;
                        for (float p = 0.0f; p < len; p += step) {
                            float d = std::min(seg, len - p);
                            Rect sr = horiz ? Rect{er.x + p, er.y, d, er.h} : Rect{er.x, er.y + p, er.w, d};
                            batch.push_rounded_rect(sr, dotted ? ebw * 0.5f : 0.0f, ec.r, ec.g, ec.b, a);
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
                if (!rect_visible_y(r, clip)) break;
                if (!cmd.image || !cmd.image->valid()) break;
                const bool has_css_filter = (cmd.filter_invert > 0.005f ||
                                             cmd.filter_grayscale > 0.005f ||
                                             std::fabs(cmd.filter_brightness - 1.0f) > 0.005f);
                if (gpu_accel.available() && (has_css_filter || cmd.radius >= 0.75f)) {
                    GLuint base_tex = ensure_image_tex(*cmd.image, 0.0f, 0.0f, 1.0f);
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
                    batch.flush();
                    gpu_accel.begin_frame(vw, vh);
                    gpu_accel.set_scissor(clip);
                    GpuTextureQuadParams qp;
                    qp.tex_id = base_tex;
                    qp.dst_rect = r;
                    qp.u0 = u0; qp.v0 = v0; qp.u1 = u1; qp.v1 = v1;
                    qp.opacity = cmd.opacity;
                    qp.radii = CornerRadii::uniform(cmd.radius);
                    qp.filter.invert = cmd.filter_invert;
                    qp.filter.grayscale = cmd.filter_grayscale;
                    qp.filter.brightness = cmd.filter_brightness;
                    if (batch.has_xform) qp.set_affine_2d(batch.xform);
                    gpu_accel.draw_gpu_texture_quad(qp);
                    gpu_accel.end_frame();
                    break;
                }
                GLuint tex = ensure_image_tex(*cmd.image, cmd.filter_invert,
                                              cmd.filter_grayscale, cmd.filter_brightness);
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
                if (cmd.radius >= 0.75f) {
                    batch.push_rounded_textured_rect(r, cmd.radius, u0, v0, u1, v1, 255, 255, 255, a);
                } else {
                    batch.push_quad(r.x, r.y, r.x + r.w, r.y + r.h, u0, v0, u1, v1, 255, 255, 255, a);
                }
                break;
            }
            }
        }
        batch.flush();
        batch.clear_transform();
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
    glGenTextures(1, &_impl->atlas_tex);
    glBindTexture(GL_TEXTURE_2D, _impl->atlas_tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    _impl->batch.verts.reserve(4096);
    _impl->reset_atlas();
    _impl->flush_atlas();
    _impl->gpu_accel.init();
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
        _impl->clear_filtered_textures();
        _impl->poly_tri_cache.clear();
        _impl->glyphs.clear();
        _impl->atlas_rgba.clear();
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
    const std::vector<DrawCmd>& chrome_list = chrome_override ? *chrome_override : dl.chrome_cmds;
    _impl->render_cmds(chrome_list, fonts, 0.0f, full_clip, vw, vh);

    _impl->end_frame();
#else
    (void)cache; (void)dl; (void)fonts;
    (void)vt; (void)vw; (void)vh; (void)chrome_override;
#endif
}

} // namespace brwsr
