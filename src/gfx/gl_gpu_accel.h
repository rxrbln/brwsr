// Native OpenGL 3.3+ / 4.3 GPU Acceleration Engine (krnl native libGL + Linux OpenGL)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "core/color.h"
#include "gfx/display_list.h"

#include <cstddef>
#include <cstdint>
#include <memory>

namespace brwsr {

// Independent 4-corner radii in CSS pixel order: top-left, top-right, bottom-right, bottom-left.
struct CornerRadii {
    float tl = 0.0f;
    float tr = 0.0f;
    float br = 0.0f;
    float bl = 0.0f;

    static constexpr CornerRadii zero() { return {0.0f, 0.0f, 0.0f, 0.0f}; }
    static constexpr CornerRadii uniform(float r) { return {r, r, r, r}; }
    constexpr bool any() const { return tl > 0.0f || tr > 0.0f || br > 0.0f || bl > 0.0f; }
};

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

static constexpr int kMaxGpuGradientStops = 16;

struct GpuGradientStop {
    Color color;
    float position = 0.0f; // normalized stop position (typically 0..1)
};

enum class GpuGradientKind : uint8_t {
    Linear = 0,
    Radial = 1,
    Conic  = 2,
};

struct GpuGradientParams {
    GpuGradientKind kind = GpuGradientKind::Linear;
    bool            repeating = false;
    // Rect-local pixel coordinates (origin at top-left of destination rect):
    //   Linear: (x0, y0) -> (x1, y1) gradient line
    //   Radial: center (x0, y0), ellipse radii (x1, y1)
    //   Conic:  center (x0, y0), x1 = start angle in radians (0 = 12 o'clock, clockwise)
    float           x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;
    int             stop_count = 0;
    GpuGradientStop stops[kMaxGpuGradientStops]{};
    CornerRadii     radii{};
    float           opacity = 1.0f;
};

// Batched glyph quad for GPU glyph atlas text rendering.
struct GpuGlyphQuad {
    float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;
    float u0 = 0.0f, v0 = 0.0f, u1 = 1.0f, v1 = 1.0f;
    Color color = Color::black();
};

enum class GpuYuvFormat : uint8_t {
    I420 = 0, // 3 planar 8-bit buffers: Y (W x H), U (W/2 x H/2), V (W/2 x H/2)
    Nv12 = 1, // 2 planes: Y (W x H) + interleaved UV (W/2 x H/2, 2 bytes/sample)
};

enum class GpuYuvMatrix : uint8_t {
    Bt601 = 0,
    Bt709 = 1,
};

struct GpuYuvFrame {
    const uint8_t* y_plane = nullptr;
    const uint8_t* u_plane = nullptr; // U plane for I420, interleaved UV plane for NV12
    const uint8_t* v_plane = nullptr; // V plane for I420 (unused for NV12)
    int            y_stride = 0;      // bytes per row (0 = tightly packed)
    int            u_stride = 0;      // bytes per row (0 = tightly packed)
    int            v_stride = 0;      // bytes per row (0 = tightly packed)
    int            width = 0;
    int            height = 0;
    GpuYuvFormat   format = GpuYuvFormat::I420;
    GpuYuvMatrix   matrix = GpuYuvMatrix::Bt709;
    bool           full_range = false;
};

// Parameters for zero-readback GPU compositing of an existing GL_TEXTURE_2D
// (e.g., WebGL FBO color attachment, hardware 2D canvas, or tile texture).
struct GpuTextureQuadParams {
    uint32_t        tex_id = 0;
    Rect            dst_rect{};
    float           u0 = 0.0f, v0 = 0.0f, u1 = 1.0f, v1 = 1.0f;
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

    // Populates transform[16] from DisplayList's 2D affine [a, b, c, d, tx, ty].
    void set_affine_2d(const float m[6]) {
        has_transform = true;
        transform[0] = m[0]; transform[1] = m[1]; transform[2]  = 0.0f; transform[3]  = 0.0f;
        transform[4] = m[2]; transform[5] = m[3]; transform[6]  = 0.0f; transform[7]  = 0.0f;
        transform[8] = 0.0f; transform[9] = 0.0f; transform[10] = 1.0f; transform[11] = 0.0f;
        transform[12] = m[4]; transform[13] = m[5]; transform[14] = 0.0f; transform[15] = 1.0f;
    }
};

// Self-contained OpenGL 3.3+ (with optional OpenGL 4.3 compute) 2D GPU acceleration backend.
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
    bool has_compute() const;
    int  glsl_version() const;
    const char* last_error() const;

    // Frame & state management (saves GL state on begin_frame, restores cleanly on end_frame;
    // standalone draw_* calls outside begin_frame/end_frame also auto-save/restore GL state).
    void begin_frame(int viewport_w, int viewport_h);
    void set_transform_2d(const float m[6]);
    void clear_transform();
    void set_scissor(const Rect& clip_rect);
    void clear_scissor();
    void flush();
    void end_frame();

    // 2. Streaming VBO Quad/Batch Renderer
    void draw_solid_quad(Rect r, Color c, float opacity = 1.0f);
    void draw_textured_quad(uint32_t tex_id, Rect r,
                            float u0, float v0, float u1, float v1,
                            Color tint = Color::white(), float opacity = 1.0f);

    // 3. GPU SDF 2D Primitives (analytic fwidth AA, 4 independent corner radii)
    bool draw_sdf_rect(Rect r, Color fill, CornerRadii radii, float opacity = 1.0f);
    bool draw_sdf_rect(Rect r, Color fill, float uniform_radius, float opacity = 1.0f);
    bool draw_sdf_border(Rect r, float bt, float br, float bb, float bl,
                         Color ct, Color cr, Color cb, Color cl,
                         CornerRadii radii, float opacity = 1.0f);
    bool draw_sdf_border(Rect r, float width, Color color,
                         CornerRadii radii, float opacity = 1.0f);
    bool draw_sdf_shadow(Rect box, Color color, float blur_radius, float spread,
                         CornerRadii radii, bool inset = false, float opacity = 1.0f);

    // 4. GPU Analytical Gradients (up to 16 stops, repeating, optional SDF rounded clip)
    bool draw_gradient(Rect r, const GpuGradientParams& params);
    bool draw_linear_gradient(Rect r, float x0, float y0, float x1, float y1,
                              const GpuGradientStop* stops, int stop_count,
                              bool repeating = false, CornerRadii radii = {},
                              float opacity = 1.0f);
    bool draw_radial_gradient(Rect r, float cx, float cy, float rx, float ry,
                              const GpuGradientStop* stops, int stop_count,
                              bool repeating = false, CornerRadii radii = {},
                              float opacity = 1.0f);
    bool draw_conic_gradient(Rect r, float cx, float cy, float start_angle_rad,
                             const GpuGradientStop* stops, int stop_count,
                             bool repeating = false, CornerRadii radii = {},
                             float opacity = 1.0f);

    // 5. GPU CSS Filter & Two-Pass Separable Gaussian Blur / backdrop-filter: blur()
    bool draw_filtered_texture(uint32_t tex_id, Rect r, const CssFilterParams& filter,
                               float u0 = 0.0f, float v0 = 0.0f,
                               float u1 = 1.0f, float v1 = 1.0f,
                               CornerRadii radii = {}, bool flip_y = false);

    // Runs a separable H+V Gaussian blur (GL 4.3 compute shader when available, else FBO ping-pong)
    // on src_tex and returns an internal blurred GL_TEXTURE_2D handle (valid until next blur call
    // or shutdown). If out_u_max / out_v_max are non-null, returns the valid UV subrect [0..u_max,
    // 0..v_max] inside the pooled texture; if null, ensures [0..1, 0..1] covers the exact blurred
    // result with zero padding. Returns 0 on failure.
    uint32_t blur_texture_fbo(uint32_t src_tex, int width, int height,
                              float sigma_px, bool half_res = true,
                              float* out_u_max = nullptr, float* out_v_max = nullptr);

    // Captures the current framebuffer region under r, runs separable Gaussian blur on GPU,
    // and composites the blurred backdrop back with optional rounded-rect SDF mask & CSS filter.
    bool draw_backdrop_blur(Rect r, float blur_radius_px, CornerRadii radii = {},
                            float opacity = 1.0f, const CssFilterParams* extra_filter = nullptr);

    // 6. Zero-Readback GPU WebGL / Canvas / External Texture Layer Compositor
    bool draw_gpu_texture_quad(const GpuTextureQuadParams& params);

    // 7. GPU Planar YUV420p (I420) / NV12 -> RGB Video Compositor
    bool upload_yuv420_frame(uint64_t video_key, const GpuYuvFrame& frame);
    bool draw_yuv420_video(uint64_t video_key, Rect r, CornerRadii radii = {},
                           float opacity = 1.0f,
                           float u0 = 0.0f, float v0 = 0.0f,
                           float u1 = 1.0f, float v1 = 1.0f);
    void release_yuv_video(uint64_t video_key);

    // 8. GPU Glyph Atlas Text Shader (batched streaming VBO pass)
    bool draw_glyph_quads(uint32_t atlas_tex_id, const GpuGlyphQuad* quads, size_t count,
                          bool single_channel_alpha = false, float opacity = 1.0f);

private:
    struct Impl;
    std::unique_ptr<Impl> _impl;
};

} // namespace brwsr
