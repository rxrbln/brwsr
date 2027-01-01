// Native OpenGL 3.3+ / 4.3 GPU Acceleration Engine (krnl native libGL + Linux OpenGL)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "core/color.h"
#include "gfx/display_list.h"
#include "gfx/gpu.h"
#include "gfx/sw_raster.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace brwsr {

// W3C Filter Effects Level 1 color-matrix filter parameters evaluated in a single GPU pass.
struct CssFilterParams {
    float brightness     = 1.0f; // >= 0 (1 = identity)
    float contrast       = 1.0f; // >= 0 (1 = identity)
    float grayscale      = 0.0f; // 0..1 (0 = identity)
    float sepia          = 0.0f; // 0..1 (0 = identity)
    float saturate       = 1.0f; // >= 0 (1 = identity)
    float hue_rotate_deg = 0.0f; // degrees (0 = identity)
    float invert         = 0.0f; // 0..1 (0 = identity)
    float opacity        = 1.0f; // 0..1 (1 = identity)

    bool is_identity() const;

    // Builds column-major 4x4 color matrix (mat16) + 4-component additive bias (bias4)
    // such that out_rgba = clamp(mat4 * in_rgba + bias4, 0, 1).
    void build_color_matrix(float mat16[16], float bias4[4]) const;
};

// Batched glyph quad for GPU glyph atlas text rendering.
struct GpuGlyphQuad {
    float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;
    float u0 = 0.0f, v0 = 0.0f, u1 = 1.0f, v1 = 1.0f;
    Color color = Color::black();
};

// Parameters for zero-readback GPU compositing of an existing GL_TEXTURE_2D
// (e.g., WebGL FBO color attachment, hardware 2D canvas, or tile texture).
struct GpuTextureQuadParams {
    uint32_t        tex_id = 0;
    Rect            dst_rect{};
    float           u0 = 0.0f, v0 = 0.0f, u1 = 1.0f, v1 = 1.0f;
    float           uv_min[2] = {0.0f, 0.0f}, uv_max[2] = {1.0f, 1.0f}; // samples stay inside
    bool            flip_y = false;        // true for bottom-left origin GL FBO textures (WebGL)
    bool            premultiplied = false; // true if texture RGB is premultiplied by alpha
    float           opacity = 1.0f;
    CornerRadii     radii{};               // optional 4-corner SDF rounded-rect clip
    CssFilterParams filter{};              // optional GPU CSS color-matrix filter
    bool            has_transform = false;
    // Column-major 4x4 transform in viewport pixel coordinates (supports affine & perspective)
    float           transform[16] = {
        1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f,
        0.0f, 0.0f, 0.0f, 1.0f,
    };
};

// Self-contained OpenGL 3.3+ 2D GPU acceleration backend.
// Works identically on krnl native libGL and Linux OpenGL, and degrades cleanly
// (available() == false) when no shader-capable GL context is active.
class GlGpuAccel {
public:
    GlGpuAccel();
    ~GlGpuAccel();

    GlGpuAccel(const GlGpuAccel&) = delete;
    GlGpuAccel& operator=(const GlGpuAccel&) = delete;

    // Lifecycle & capability queries
    bool init();
    void shutdown();
    bool available() const;
    int  glsl_version() const;
    const char* last_error() const;
    bool has_mipmaps() const;
    // Builds the mip levels of the texture bound to GL_TEXTURE_2D.
    void generate_mipmap();

    // Frame & state management (saves GL state on begin_frame when save_restore_state is true,
    // restores cleanly on end_frame; pass save_restore_state=false when caller manages its own GL
    // state to eliminate 18x per-frame glGet* stalls).
    void begin_frame(int viewport_w, int viewport_h, bool save_restore_state = true);
    // Draws into an RGBA texture of w x h, cleared, until end_texture(); its first row is the lowest one.
    // The caller sets the scissor, transform and stencil after both.
    bool begin_texture(uint32_t tex_id, int w, int h);
    void end_texture();
    void set_transform(const Planar& m);
    void clear_transform();
    void set_scissor(const Rect& clip_rect);
    void invalidate_tex0();
    void flush();
    void end_frame();

    // What is drawn until pop_round_clip() is cut by the shaders; false if there are as many around it as they take.
    bool push_round_clip(const Rect& r, const CornerRadii& radii);
    void pop_round_clip();
    // For other shapes: what is under `runs` of window pixels comes back by pop_clip(), whatever was drawn meanwhile. Only `drawn` can change.
    bool push_clip(const std::vector<ClipRun>& runs, int mid_x, int mid_y, const std::vector<Rect>& drawn);
    void pop_clip();

    // 2. Streaming VBO Quad/Batch Renderer
    void draw_solid_quad(Rect r, Color c, float opacity = 1.0f);
    void draw_solid_triangles(const float* xy, size_t vert_count, Color c, float opacity = 1.0f);
    // The texture holds premultiplied colours.
    void draw_textured_quad(uint32_t tex_id, Rect r,
                            float u0, float v0, float u1, float v1,
                            Color tint = Color::white(), float opacity = 1.0f);

    // 3. GPU SDF 2D Primitives (analytic fwidth AA, 4 independent corner radii)
    bool draw_sdf_rect(Rect r, Color fill, CornerRadii radii, float opacity = 1.0f);
    bool draw_sdf_border(Rect r, float bt, float br, float bb, float bl,
                         Color ct, Color cr, Color cb, Color cl,
                         CornerRadii radii, float opacity = 1.0f);
    bool draw_sdf_shadow(Rect box, Color color, float blur_radius, float spread,
                         CornerRadii radii, bool inset = false, float opacity = 1.0f,
                         float offset_x = 0.0f, float offset_y = 0.0f,
                         Rect cut = {}, CornerRadii cut_radii = {}); // an outset shadow leaves out `cut`

    // 4. GPU Analytical Gradients (up to 16 stops, repeating, optional SDF rounded clip)
    bool draw_gradient(Rect r, const GpuGradientParams& params);

    // 5. backdrop-filter
    // Filters what is in the framebuffer under `r`, given in window pixels, as far as `clip` shows it.
    // `scale` converts px to pixels; drop-shadow() does nothing here. Without the effects of krnl/lib/gfx it goes through memory.
    bool draw_backdrop(Rect r, const Rect& clip, const FilterList& filters, float scale, CornerRadii radii, float opacity);

    // 6. Zero-Readback GPU WebGL / Canvas / External Texture Layer Compositor
    bool draw_gpu_texture_quad(const GpuTextureQuadParams& params);

    // Draws a premultiplied texture with a CSS blend mode against what is in the framebuffer.
    bool draw_blended_quad(uint32_t tex_id, Rect r, float opacity, BlendMode mode,
                           float u0 = 0.0f, float v0 = 0.0f, float u1 = 1.0f, float v1 = 1.0f);

    // Filters of a layer, whose premultiplied content is a texture of w x h pixels; stays on the GPU. `area`, in its pixels, may
    // reach beyond it. False if that has to be done in C++. The caller releases `out`.
    bool filter_texture(uint32_t tex_id, int w, int h, const FilterList& filters, float scale, const gfx::Area& area, gfx::Image& out);
    void release_filtered(gfx::Image& image);
    bool draw_filtered(const gfx::Image& image, Rect r, float opacity, BlendMode mode);
    // False if the context is not able to, or so little was filtered so far that making the shaders would take longer
    bool has_effects();
    void add_filter_time(double ms); // in C++ for this window
    // At once by shaders, or always by C++, to compare
    void set_effects(bool on);

    // 7. GPU Glyph Atlas Text Shader (batched streaming VBO pass)
    bool draw_glyph_quads(uint32_t atlas_tex_id, const GpuGlyphQuad* quads, size_t count,
                          bool single_channel_alpha = false, float opacity = 1.0f);

private:
    struct Impl;
    std::unique_ptr<Impl> _impl;
};

} // namespace brwsr
