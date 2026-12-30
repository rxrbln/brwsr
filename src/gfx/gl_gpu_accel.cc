// Native OpenGL 3.3+ / 4.3 GPU Acceleration Engine (krnl native libGL + Linux OpenGL)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/gl_gpu_accel.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#if defined(BRWSR_KRNL)
#include <GL/gl.h>
#elif defined(BRWSR_HAS_GL)
#include <GL/gl.h>
#include <dlfcn.h>
#ifdef BRWSR_HAS_SDL2
#include <SDL2/SDL.h>
#endif
#endif

namespace brwsr {

namespace {

constexpr float kPi = 3.14159265358979323846f;

void mul_color_affine(float m_dst[16], float b_dst[4],
                      const float m_a[16], const float b_a[4],
                      const float m_b[16], const float b_b[4]) {
    float mr[16]{};
    float br[4]{};
    for (int col = 0; col < 4; ++col) {
        for (int row = 0; row < 4; ++row) {
            float sum = 0.0f;
            for (int k = 0; k < 4; ++k) {
                sum += m_a[k * 4 + row] * m_b[col * 4 + k];
            }
            mr[col * 4 + row] = sum;
        }
    }
    for (int row = 0; row < 4; ++row) {
        float sum = b_a[row];
        for (int k = 0; k < 4; ++k) {
            sum += m_a[k * 4 + row] * b_b[k];
        }
        br[row] = sum;
    }
    std::memcpy(m_dst, mr, sizeof(mr));
    std::memcpy(b_dst, br, sizeof(br));
}

void set_mat4_identity(float m[16]) {
    std::memset(m, 0, sizeof(float) * 16);
    m[0] = m[5] = m[10] = m[15] = 1.0f;
}

void set_mat4_rgb(float m[16],
                  float r0, float r1, float r2,
                  float g0, float g1, float g2,
                  float b0, float b1, float b2) {
    set_mat4_identity(m);
    // Column-major: m[col * 4 + row]
    m[0] = r0; m[4] = r1; m[8]  = r2;
    m[1] = g0; m[5] = g1; m[9]  = g2;
    m[2] = b0; m[6] = b1; m[10] = b2;
}

} // namespace

// ============================================================================
// CssFilterParams (platform-independent W3C Filter Effects Level 1 color matrix)
// ============================================================================

bool CssFilterParams::is_identity() const {
    return std::fabs(brightness - 1.0f) < 1e-4f &&
           std::fabs(contrast - 1.0f) < 1e-4f &&
           std::fabs(grayscale) < 1e-4f &&
           std::fabs(sepia) < 1e-4f &&
           std::fabs(saturate - 1.0f) < 1e-4f &&
           std::fabs(hue_rotate_deg) < 1e-4f &&
           std::fabs(invert) < 1e-4f &&
           std::fabs(opacity - 1.0f) < 1e-4f;
}

void CssFilterParams::build_color_matrix(float mat16[16], float bias4[4]) const {
    set_mat4_identity(mat16);
    bias4[0] = bias4[1] = bias4[2] = bias4[3] = 0.0f;

    auto apply = [&](const float m[16], const float b[4]) {
        mul_color_affine(mat16, bias4, m, b, mat16, bias4);
    };

    // 1. Invert (0..1)
    if (std::fabs(invert) > 1e-4f) {
        const float iv = std::clamp(invert, 0.0f, 1.0f);
        const float s = 1.0f - 2.0f * iv;
        float m[16];
        set_mat4_rgb(m, s, 0.0f, 0.0f, 0.0f, s, 0.0f, 0.0f, 0.0f, s);
        const float b[4] = {iv, iv, iv, 0.0f};
        apply(m, b);
    }

    // 2. Grayscale (0..1, Rec.709 luminance)
    if (std::fabs(grayscale) > 1e-4f) {
        const float g = std::clamp(grayscale, 0.0f, 1.0f);
        const float ig = 1.0f - g;
        float m[16];
        set_mat4_rgb(m,
                     0.2126f + 0.7874f * ig, 0.7152f - 0.7152f * ig, 0.0722f - 0.0722f * ig,
                     0.2126f - 0.2126f * ig, 0.7152f + 0.2848f * ig, 0.0722f - 0.0722f * ig,
                     0.2126f - 0.2126f * ig, 0.7152f - 0.7152f * ig, 0.0722f + 0.9278f * ig);
        const float b[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        apply(m, b);
    }

    // 3. Sepia (0..1, W3C Filter Effects L1)
    if (std::fabs(sepia) > 1e-4f) {
        const float s = std::clamp(sepia, 0.0f, 1.0f);
        const float is = 1.0f - s;
        float m[16];
        set_mat4_rgb(m,
                     0.393f + 0.607f * is, 0.769f - 0.769f * is, 0.189f - 0.189f * is,
                     0.349f - 0.349f * is, 0.686f + 0.314f * is, 0.168f - 0.168f * is,
                     0.272f - 0.272f * is, 0.534f - 0.534f * is, 0.131f + 0.869f * is);
        const float b[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        apply(m, b);
    }

    // 4. Saturate (>= 0, W3C Filter Effects L1)
    if (std::fabs(saturate - 1.0f) > 1e-4f) {
        const float k = std::max(0.0f, saturate);
        float m[16];
        set_mat4_rgb(m,
                     0.213f + 0.787f * k, 0.715f - 0.715f * k, 0.072f - 0.072f * k,
                     0.213f - 0.213f * k, 0.715f + 0.285f * k, 0.072f - 0.072f * k,
                     0.213f - 0.213f * k, 0.715f - 0.715f * k, 0.072f + 0.928f * k);
        const float b[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        apply(m, b);
    }

    // 5. Hue-rotate (degrees, W3C Filter Effects L1)
    if (std::fabs(hue_rotate_deg) > 1e-4f) {
        const float rad = hue_rotate_deg * (kPi / 180.0f);
        const float c = std::cos(rad);
        const float s = std::sin(rad);
        float m[16];
        set_mat4_rgb(m,
                     0.213f + 0.787f * c - 0.213f * s, 0.715f - 0.715f * c - 0.715f * s, 0.072f - 0.072f * c + 0.928f * s,
                     0.213f - 0.213f * c + 0.143f * s, 0.715f + 0.285f * c + 0.140f * s, 0.072f - 0.072f * c - 0.283f * s,
                     0.213f - 0.213f * c - 0.787f * s, 0.715f - 0.715f * c + 0.715f * s, 0.072f + 0.928f * c + 0.072f * s);
        const float b[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        apply(m, b);
    }

    // 6. Brightness (>= 0)
    if (std::fabs(brightness - 1.0f) > 1e-4f) {
        const float br = std::max(0.0f, brightness);
        float m[16];
        set_mat4_rgb(m, br, 0.0f, 0.0f, 0.0f, br, 0.0f, 0.0f, 0.0f, br);
        const float b[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        apply(m, b);
    }

    // 7. Contrast (>= 0)
    if (std::fabs(contrast - 1.0f) > 1e-4f) {
        const float ct = std::max(0.0f, contrast);
        const float off = 0.5f * (1.0f - ct);
        float m[16];
        set_mat4_rgb(m, ct, 0.0f, 0.0f, 0.0f, ct, 0.0f, 0.0f, 0.0f, ct);
        const float b[4] = {off, off, off, 0.0f};
        apply(m, b);
    }

    // 8. Opacity (0..1)
    if (std::fabs(opacity - 1.0f) > 1e-4f) {
        const float op = std::clamp(opacity, 0.0f, 1.0f);
        float m[16];
        set_mat4_identity(m);
        m[15] = op;
        const float b[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        apply(m, b);
    }
}

#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)

namespace {

#ifndef APIENTRY
#define APIENTRY
#endif

// Standard OpenGL 2.0 - 4.3 enum constants (avoids host <GL/glext.h> dependencies)
constexpr GLenum kGlArrayBuffer                    = 0x8892u;
constexpr GLenum kGlElementArrayBuffer             = 0x8893u;
constexpr GLenum kGlArrayBufferBinding             = 0x8894u;
constexpr GLenum kGlElementArrayBufferBinding      = 0x8895u;
constexpr GLenum kGlStreamDraw                     = 0x88E0u;
constexpr GLenum kGlStaticDraw                     = 0x88E4u;
constexpr GLenum kGlWriteOnly                      = 0x88B9u;

constexpr GLenum kGlFragmentShader                 = 0x8B30u;
constexpr GLenum kGlVertexShader                   = 0x8B31u;
constexpr GLenum kGlComputeShader                  = 0x91B9u;
constexpr GLenum kGlCompileStatus                  = 0x8B81u;
constexpr GLenum kGlLinkStatus                     = 0x8B82u;
constexpr GLenum kGlShadingLanguageVersion         = 0x8B8Cu;
constexpr GLenum kGlCurrentProgram                 = 0x8B8Du;
constexpr GLenum kGlVertexArrayBinding             = 0x85B5u;

constexpr GLenum kGlFramebuffer                    = 0x8D40u;
constexpr GLenum kGlFramebufferBinding             = 0x8CA6u;
constexpr GLenum kGlColorAttachment0               = 0x8CE0u;
constexpr GLenum kGlFramebufferComplete            = 0x8CD5u;

constexpr GLenum kGlTexture0                       = 0x84C0u;
constexpr GLenum kGlTexture1                       = 0x84C1u;
constexpr GLenum kGlTexture2                       = 0x84C2u;
constexpr GLenum kGlActiveTexture                  = 0x84E0u;
constexpr GLenum kGlTextureBinding2D               = 0x8069u;
constexpr GLenum kGlClampToEdge                    = 0x812Fu;

constexpr GLenum kGlRed                            = 0x1903u;
constexpr GLenum kGlRg                             = 0x8227u;
constexpr GLenum kGlR8                             = 0x8229u;
constexpr GLenum kGlRg8                            = 0x822Bu;
constexpr GLenum kGlRgba8                          = 0x8058u;
constexpr GLenum kGlLuminance                      = 0x1909u;
constexpr GLenum kGlLuminanceAlpha                 = 0x190Au;

constexpr GLenum kGlBlendDstRgb                    = 0x80C8u;
constexpr GLenum kGlBlendSrcRgb                    = 0x80C9u;
constexpr GLenum kGlBlendDstAlpha                  = 0x80CAu;
constexpr GLenum kGlBlendSrcAlpha                  = 0x80CBu;

constexpr GLenum kGlMajorVersion                   = 0x821Bu;
constexpr GLenum kGlMinorVersion                   = 0x821Cu;
constexpr GLenum kGlNumExtensions                  = 0x821Du;

constexpr GLbitfield kGlTextureFetchBarrierBit     = 0x00000008u;
constexpr GLbitfield kGlShaderImageAccessBarrier   = 0x00000020u;

constexpr int   kMaxRingQuads   = 16384; // 65536 vertices, exact uint16_t index range
constexpr int   kMaxRingVerts   = kMaxRingQuads * 4;
constexpr int   kMaxRingIndices = kMaxRingQuads * 6;
constexpr int   kMaxBlurTaps    = 9;     // 9 bilinear taps = 17-texel Gaussian kernel per pass
constexpr int   kMaxYuvSlots    = 16;

enum class ShaderDialect : uint8_t {
    None    = 0,
    Glsl120 = 1,
    Glsl130 = 2,
    Glsl330 = 3,
};

struct BatchVert {
    float   x, y;
    float   u, v;
    uint8_t r, g, b, a;
};
static_assert(sizeof(BatchVert) == 20, "BatchVert must be tightly packed 20 bytes");

// Unified GL 2.0/3.3/4.3 function table (direct ::gl* on krnl, dynamic loader on Linux)
struct GlProcs {
    using FnCreateShader             = GLuint (APIENTRY*)(GLenum);
    using FnDeleteShader             = void   (APIENTRY*)(GLuint);
    using FnShaderSource             = void   (APIENTRY*)(GLuint, GLsizei, const char* const*, const GLint*);
    using FnCompileShader            = void   (APIENTRY*)(GLuint);
    using FnGetShaderiv              = void   (APIENTRY*)(GLuint, GLenum, GLint*);
    using FnGetShaderInfoLog         = void   (APIENTRY*)(GLuint, GLsizei, GLsizei*, char*);

    using FnCreateProgram            = GLuint (APIENTRY*)(void);
    using FnDeleteProgram            = void   (APIENTRY*)(GLuint);
    using FnAttachShader             = void   (APIENTRY*)(GLuint, GLuint);
    using FnLinkProgram              = void   (APIENTRY*)(GLuint);
    using FnUseProgram               = void   (APIENTRY*)(GLuint);
    using FnGetProgramiv             = void   (APIENTRY*)(GLuint, GLenum, GLint*);
    using FnGetProgramInfoLog        = void   (APIENTRY*)(GLuint, GLsizei, GLsizei*, char*);
    using FnBindAttribLocation       = void   (APIENTRY*)(GLuint, GLuint, const char*);
    using FnBindFragDataLocation     = void   (APIENTRY*)(GLuint, GLuint, const char*);
    using FnGetUniformLocation       = GLint  (APIENTRY*)(GLuint, const char*);

    using FnUniform1i                = void   (APIENTRY*)(GLint, GLint);
    using FnUniform1f                = void   (APIENTRY*)(GLint, GLfloat);
    using FnUniform2f                = void   (APIENTRY*)(GLint, GLfloat, GLfloat);
    using FnUniform3f                = void   (APIENTRY*)(GLint, GLfloat, GLfloat, GLfloat);
    using FnUniform4f                = void   (APIENTRY*)(GLint, GLfloat, GLfloat, GLfloat, GLfloat);
    using FnUniform1fv               = void   (APIENTRY*)(GLint, GLsizei, const GLfloat*);
    using FnUniform4fv               = void   (APIENTRY*)(GLint, GLsizei, const GLfloat*);
    using FnUniformMatrix3fv         = void   (APIENTRY*)(GLint, GLsizei, GLboolean, const GLfloat*);
    using FnUniformMatrix4fv         = void   (APIENTRY*)(GLint, GLsizei, GLboolean, const GLfloat*);

    using FnGenBuffers               = void   (APIENTRY*)(GLsizei, GLuint*);
    using FnDeleteBuffers            = void   (APIENTRY*)(GLsizei, const GLuint*);
    using FnBindBuffer               = void   (APIENTRY*)(GLenum, GLuint);
    using FnBufferData               = void   (APIENTRY*)(GLenum, ptrdiff_t, const void*, GLenum);
    using FnBufferSubData            = void   (APIENTRY*)(GLenum, ptrdiff_t, ptrdiff_t, const void*);

    using FnGenVertexArrays          = void   (APIENTRY*)(GLsizei, GLuint*);
    using FnDeleteVertexArrays       = void   (APIENTRY*)(GLsizei, const GLuint*);
    using FnBindVertexArray          = void   (APIENTRY*)(GLuint);

    using FnEnableVertexAttribArray  = void   (APIENTRY*)(GLuint);
    using FnDisableVertexAttribArray = void   (APIENTRY*)(GLuint);
    using FnVertexAttribPointer      = void   (APIENTRY*)(GLuint, GLint, GLenum, GLboolean, GLsizei, const void*);

    using FnGenFramebuffers          = void   (APIENTRY*)(GLsizei, GLuint*);
    using FnDeleteFramebuffers       = void   (APIENTRY*)(GLsizei, const GLuint*);
    using FnBindFramebuffer          = void   (APIENTRY*)(GLenum, GLuint);
    using FnFramebufferTexture2D     = void   (APIENTRY*)(GLenum, GLenum, GLenum, GLuint, GLint);
    using FnCheckFramebufferStatus   = GLenum (APIENTRY*)(GLenum);
    using FnBlitFramebuffer          = void   (APIENTRY*)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum);

    using FnActiveTexture            = void   (APIENTRY*)(GLenum);
    using FnBlendFuncSeparate        = void   (APIENTRY*)(GLenum, GLenum, GLenum, GLenum);
    using FnGenerateMipmap           = void   (APIENTRY*)(GLenum);
    using FnGetStringi               = const GLubyte* (APIENTRY*)(GLenum, GLuint);

    // GL 4.3 Compute Shader optional entry points
    using FnDispatchCompute          = void   (APIENTRY*)(GLuint, GLuint, GLuint);
    using FnBindImageTexture         = void   (APIENTRY*)(GLuint, GLuint, GLint, GLboolean, GLint, GLenum, GLenum);
    using FnMemoryBarrier            = void   (APIENTRY*)(GLbitfield);

    FnCreateShader             CreateShader = nullptr;
    FnDeleteShader             DeleteShader = nullptr;
    FnShaderSource             ShaderSource = nullptr;
    FnCompileShader            CompileShader = nullptr;
    FnGetShaderiv              GetShaderiv = nullptr;
    FnGetShaderInfoLog         GetShaderInfoLog = nullptr;

    FnCreateProgram            CreateProgram = nullptr;
    FnDeleteProgram            DeleteProgram = nullptr;
    FnAttachShader             AttachShader = nullptr;
    FnLinkProgram              LinkProgram = nullptr;
    FnUseProgram               UseProgram = nullptr;
    FnGetProgramiv             GetProgramiv = nullptr;
    FnGetProgramInfoLog        GetProgramInfoLog = nullptr;
    FnBindAttribLocation       BindAttribLocation = nullptr;
    FnBindFragDataLocation     BindFragDataLocation = nullptr;
    FnGetUniformLocation       GetUniformLocation = nullptr;

    FnUniform1i                Uniform1i = nullptr;
    FnUniform1f                Uniform1f = nullptr;
    FnUniform2f                Uniform2f = nullptr;
    FnUniform3f                Uniform3f = nullptr;
    FnUniform4f                Uniform4f = nullptr;
    FnUniform1fv               Uniform1fv = nullptr;
    FnUniform4fv               Uniform4fv = nullptr;
    FnUniformMatrix3fv         UniformMatrix3fv = nullptr;
    FnUniformMatrix4fv         UniformMatrix4fv = nullptr;

    FnGenBuffers               GenBuffers = nullptr;
    FnDeleteBuffers            DeleteBuffers = nullptr;
    FnBindBuffer               BindBuffer = nullptr;
    FnBufferData               BufferData = nullptr;
    FnBufferSubData            BufferSubData = nullptr;

    FnGenVertexArrays          GenVertexArrays = nullptr;
    FnDeleteVertexArrays       DeleteVertexArrays = nullptr;
    FnBindVertexArray          BindVertexArray = nullptr;

    FnEnableVertexAttribArray  EnableVertexAttribArray = nullptr;
    FnDisableVertexAttribArray DisableVertexAttribArray = nullptr;
    FnVertexAttribPointer      VertexAttribPointer = nullptr;

    FnGenFramebuffers          GenFramebuffers = nullptr;
    FnDeleteFramebuffers       DeleteFramebuffers = nullptr;
    FnBindFramebuffer          BindFramebuffer = nullptr;
    FnFramebufferTexture2D     FramebufferTexture2D = nullptr;
    FnCheckFramebufferStatus   CheckFramebufferStatus = nullptr;
    FnBlitFramebuffer          BlitFramebuffer = nullptr;

    FnActiveTexture            ActiveTexture = nullptr;
    FnBlendFuncSeparate        BlendFuncSeparate = nullptr;
    FnGetStringi               GetStringi = nullptr;
    FnGenerateMipmap           GenerateMipmap = nullptr;

    FnDispatchCompute          DispatchCompute = nullptr;
    FnBindImageTexture         BindImageTexture = nullptr;
    FnMemoryBarrier            MemoryBarrier = nullptr;

#if !defined(BRWSR_KRNL)
    void* libgl_handle = nullptr;
    using FnGlxGetProc = void* (*)(const GLubyte*);
    FnGlxGetProc glx_get_proc = nullptr;

    void* raw_lookup(const char* name) {
        void* p = nullptr;
#ifdef BRWSR_HAS_SDL2
        p = SDL_GL_GetProcAddress(name);
        if (p) return p;
#endif
        if (glx_get_proc) {
            p = glx_get_proc(reinterpret_cast<const GLubyte*>(name));
            if (p) return p;
        }
        if (libgl_handle) {
            p = dlsym(libgl_handle, name);
            if (p) return p;
        }
        return dlsym(RTLD_DEFAULT, name);
    }

    template <typename Fn>
    void load(Fn& dst, const char* name) {
        void* sym = raw_lookup(name);
        if (sym) {
            static_assert(sizeof(dst) == sizeof(sym), "Function pointer size mismatch");
            std::memcpy(&dst, &sym, sizeof(dst));
        } else {
            dst = nullptr;
        }
    }
#endif

    void close() {
#if !defined(BRWSR_KRNL)
        if (libgl_handle) {
            dlclose(libgl_handle);
            libgl_handle = nullptr;
        }
        glx_get_proc = nullptr;
#endif
    }

    bool load_all() {
#if defined(BRWSR_KRNL)
        CreateShader             = ::glCreateShader;
        DeleteShader             = ::glDeleteShader;
        ShaderSource             = ::glShaderSource;
        CompileShader            = ::glCompileShader;
        GetShaderiv              = ::glGetShaderiv;
        GetShaderInfoLog         = ::glGetShaderInfoLog;

        CreateProgram            = ::glCreateProgram;
        DeleteProgram            = ::glDeleteProgram;
        AttachShader             = ::glAttachShader;
        LinkProgram              = ::glLinkProgram;
        UseProgram               = ::glUseProgram;
        GetProgramiv             = ::glGetProgramiv;
        GetProgramInfoLog        = ::glGetProgramInfoLog;
        BindAttribLocation       = ::glBindAttribLocation;
        BindFragDataLocation     = ::glBindFragDataLocation;
        GetUniformLocation       = ::glGetUniformLocation;

        Uniform1i                = ::glUniform1i;
        Uniform1f                = ::glUniform1f;
        Uniform2f                = ::glUniform2f;
        Uniform3f                = ::glUniform3f;
        Uniform4f                = ::glUniform4f;
        Uniform1fv               = ::glUniform1fv;
        Uniform4fv               = ::glUniform4fv;
        UniformMatrix3fv         = ::glUniformMatrix3fv;
        UniformMatrix4fv         = ::glUniformMatrix4fv;

        GenBuffers               = ::glGenBuffers;
        DeleteBuffers            = ::glDeleteBuffers;
        BindBuffer               = ::glBindBuffer;
        BufferData               = ::glBufferData;
        BufferSubData            = ::glBufferSubData;

        GenVertexArrays          = ::glGenVertexArrays;
        DeleteVertexArrays       = ::glDeleteVertexArrays;
        BindVertexArray          = ::glBindVertexArray;

        EnableVertexAttribArray  = ::glEnableVertexAttribArray;
        DisableVertexAttribArray = ::glDisableVertexAttribArray;
        VertexAttribPointer      = ::glVertexAttribPointer;

        GenFramebuffers          = ::glGenFramebuffers;
        DeleteFramebuffers       = ::glDeleteFramebuffers;
        BindFramebuffer          = ::glBindFramebuffer;
        FramebufferTexture2D     = ::glFramebufferTexture2D;
        CheckFramebufferStatus   = ::glCheckFramebufferStatus;
        BlitFramebuffer          = ::glBlitFramebuffer;

        ActiveTexture            = ::glActiveTexture;
        BlendFuncSeparate        = ::glBlendFuncSeparate;
        GetStringi               = ::glGetStringi;

        DispatchCompute          = ::glDispatchCompute;
        BindImageTexture         = ::glBindImageTexture;
        MemoryBarrier            = ::glMemoryBarrier;
#else
        if (!libgl_handle) {
            libgl_handle = dlopen("libGL.so.1", RTLD_LAZY | RTLD_LOCAL);
            if (!libgl_handle) libgl_handle = dlopen("libGL.so", RTLD_LAZY | RTLD_LOCAL);
        }
        if (!glx_get_proc) {
            void* sym = dlsym(libgl_handle ? libgl_handle : RTLD_DEFAULT, "glXGetProcAddressARB");
            if (!sym) sym = dlsym(libgl_handle ? libgl_handle : RTLD_DEFAULT, "glXGetProcAddress");
            if (sym) std::memcpy(&glx_get_proc, &sym, sizeof(glx_get_proc));
        }

        load(CreateShader,             "glCreateShader");
        load(DeleteShader,             "glDeleteShader");
        load(ShaderSource,             "glShaderSource");
        load(CompileShader,            "glCompileShader");
        load(GetShaderiv,              "glGetShaderiv");
        load(GetShaderInfoLog,         "glGetShaderInfoLog");

        load(CreateProgram,            "glCreateProgram");
        load(DeleteProgram,            "glDeleteProgram");
        load(AttachShader,             "glAttachShader");
        load(LinkProgram,              "glLinkProgram");
        load(UseProgram,               "glUseProgram");
        load(GetProgramiv,             "glGetProgramiv");
        load(GetProgramInfoLog,        "glGetProgramInfoLog");
        load(BindAttribLocation,       "glBindAttribLocation");
        load(BindFragDataLocation,     "glBindFragDataLocation");
        load(GetUniformLocation,       "glGetUniformLocation");

        load(Uniform1i,                "glUniform1i");
        load(Uniform1f,                "glUniform1f");
        load(Uniform2f,                "glUniform2f");
        load(Uniform3f,                "glUniform3f");
        load(Uniform4f,                "glUniform4f");
        load(Uniform1fv,               "glUniform1fv");
        load(Uniform4fv,               "glUniform4fv");
        load(UniformMatrix3fv,         "glUniformMatrix3fv");
        load(UniformMatrix4fv,         "glUniformMatrix4fv");

        load(GenBuffers,               "glGenBuffers");
        load(DeleteBuffers,            "glDeleteBuffers");
        load(BindBuffer,               "glBindBuffer");
        load(BufferData,               "glBufferData");
        load(BufferSubData,            "glBufferSubData");

        load(GenVertexArrays,          "glGenVertexArrays");
        if (!GenVertexArrays) load(GenVertexArrays, "glGenVertexArraysARB");
        load(DeleteVertexArrays,       "glDeleteVertexArrays");
        if (!DeleteVertexArrays) load(DeleteVertexArrays, "glDeleteVertexArraysARB");
        load(BindVertexArray,          "glBindVertexArray");
        if (!BindVertexArray) load(BindVertexArray, "glBindVertexArrayARB");

        load(EnableVertexAttribArray,  "glEnableVertexAttribArray");
        load(DisableVertexAttribArray, "glDisableVertexAttribArray");
        load(VertexAttribPointer,      "glVertexAttribPointer");

        load(GenFramebuffers,          "glGenFramebuffers");
        if (!GenFramebuffers) load(GenFramebuffers, "glGenFramebuffersEXT");
        load(DeleteFramebuffers,       "glDeleteFramebuffers");
        if (!DeleteFramebuffers) load(DeleteFramebuffers, "glDeleteFramebuffersEXT");
        load(BindFramebuffer,          "glBindFramebuffer");
        if (!BindFramebuffer) load(BindFramebuffer, "glBindFramebufferEXT");
        load(FramebufferTexture2D,     "glFramebufferTexture2D");
        if (!FramebufferTexture2D) load(FramebufferTexture2D, "glFramebufferTexture2DEXT");
        load(CheckFramebufferStatus,   "glCheckFramebufferStatus");
        if (!CheckFramebufferStatus) load(CheckFramebufferStatus, "glCheckFramebufferStatusEXT");
        load(BlitFramebuffer,          "glBlitFramebuffer");
        if (!BlitFramebuffer) load(BlitFramebuffer, "glBlitFramebufferEXT");

        load(ActiveTexture,            "glActiveTexture");
        load(BlendFuncSeparate,        "glBlendFuncSeparate");
        load(GetStringi,               "glGetStringi");
        load(GenerateMipmap,           "glGenerateMipmap");

        load(DispatchCompute,          "glDispatchCompute");
        load(BindImageTexture,         "glBindImageTexture");
        load(MemoryBarrier,            "glMemoryBarrier");
#endif

        return CreateShader && DeleteShader && ShaderSource && CompileShader &&
               GetShaderiv && GetShaderInfoLog &&
               CreateProgram && DeleteProgram && AttachShader && LinkProgram &&
               UseProgram && GetProgramiv && GetProgramInfoLog &&
               BindAttribLocation && GetUniformLocation &&
               Uniform1i && Uniform1f && Uniform2f && Uniform3f && Uniform4f &&
               Uniform1fv && Uniform4fv && UniformMatrix3fv && UniformMatrix4fv &&
               GenBuffers && DeleteBuffers && BindBuffer && BufferData && BufferSubData &&
               EnableVertexAttribArray && DisableVertexAttribArray && VertexAttribPointer &&
               ActiveTexture;
    }

    bool has_vao() const { return GenVertexArrays && DeleteVertexArrays && BindVertexArray; }
    bool has_fbo() const {
        return GenFramebuffers && DeleteFramebuffers && BindFramebuffer &&
               FramebufferTexture2D && CheckFramebufferStatus;
    }
    bool has_compute_procs() const { return DispatchCompute && BindImageTexture && MemoryBarrier; }
};

// Parse "M.mm..." into M*100 + mm (e.g. "3.30" -> 330, "4.30" -> 430, "1.20" -> 120)
int parse_version_hundreds(const char* s) {
    if (!s) return 0;
    while (*s && (*s < '0' || *s > '9')) ++s;
    if (!*s) return 0;
    int major = 0;
    while (*s >= '0' && *s <= '9') {
        major = major * 10 + (*s - '0');
        ++s;
    }
    int minor = 0;
    if (*s == '.') {
        ++s;
        int digits = 0;
        while (*s >= '0' && *s <= '9' && digits < 2) {
            minor = minor * 10 + (*s - '0');
            ++s;
            ++digits;
        }
        if (digits == 1) minor *= 10;
    }
    return major * 100 + minor;
}

bool has_gl_extension(const GlProcs& gl, const char* ext_name) {
    if (!ext_name || !*ext_name) return false;
    if (gl.GetStringi) {
        GLint n = 0;
        glGetIntegerv(kGlNumExtensions, &n);
        if (n > 0) {
            for (GLint i = 0; i < n; ++i) {
                const char* e = reinterpret_cast<const char*>(gl.GetStringi(GL_EXTENSIONS, static_cast<GLuint>(i)));
                if (e && std::strcmp(e, ext_name) == 0) return true;
            }
            return false;
        }
    }
    const char* all = reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS));
    if (!all) return false;
    const size_t len = std::strlen(ext_name);
    const char* p = all;
    while ((p = std::strstr(p, ext_name)) != nullptr) {
        const bool start_ok = (p == all || p[-1] == ' ');
        const bool end_ok   = (p[len] == '\0' || p[len] == ' ');
        if (start_ok && end_ok) return true;
        p += len;
    }
    return false;
}

// ============================================================================
// Portable GLSL Source Builders (330 core / 130 / 120 + 430 core compute)
// ============================================================================

std::string vs_header(ShaderDialect d) {
    switch (d) {
    case ShaderDialect::Glsl330: return "#version 330 core\n";
    case ShaderDialect::Glsl130: return "#version 130\n";
    case ShaderDialect::Glsl120: return "#version 120\n";
    case ShaderDialect::None:    return {};
    }
    return {};
}

std::string fs_header(ShaderDialect d) {
    switch (d) {
    case ShaderDialect::Glsl330: return "#version 330 core\nout vec4 frag_color;\n";
    case ShaderDialect::Glsl130: return "#version 130\nout vec4 frag_color;\n";
    case ShaderDialect::Glsl120: return "#version 120\n";
    case ShaderDialect::None:    return {};
    }
    return {};
}

const char* kw_vs_in(ShaderDialect d)  { return (d == ShaderDialect::Glsl120) ? "attribute" : "in"; }
const char* kw_vs_out(ShaderDialect d) { return (d == ShaderDialect::Glsl120) ? "varying" : "out"; }
const char* kw_fs_in(ShaderDialect d)  { return (d == ShaderDialect::Glsl120) ? "varying" : "in"; }
const char* kw_tex2d(ShaderDialect d)  { return (d == ShaderDialect::Glsl120) ? "texture2D" : "texture"; }
const char* kw_fout(ShaderDialect d)   { return (d == ShaderDialect::Glsl120) ? "gl_FragColor" : "frag_color"; }

// Shared rounded-rectangle 4-corner SDF function (radii = (tl, tr, br, bl), +Y down).
constexpr const char* kGlslSdfHelper =
    "float sd_rounded_box(vec2 p, vec2 half_size, vec4 radii) {\n"
    "    vec2 r_side = (p.x > 0.0) ? radii.yz : radii.xw;\n"
    "    float r = (p.y > 0.0) ? r_side.y : r_side.x;\n"
    "    r = min(r, min(half_size.x, half_size.y));\n"
    "    vec2 q = abs(p) - half_size + vec2(r);\n"
    "    return min(max(q.x, q.y), 0.0) + length(max(q, vec2(0.0))) - r;\n"
    "}\n";

// 1. Streaming VBO Batch Shader (solid quads, RGBA textured quads, single-channel glyph atlas)
std::string make_batch_vs(ShaderDialect d) {
    std::string s = vs_header(d);
    s += kw_vs_in(d);  s += " vec2 a_pos;\n";
    s += kw_vs_in(d);  s += " vec2 a_uv;\n";
    s += kw_vs_in(d);  s += " vec4 a_color;\n";
    s += "uniform mat4 u_mvp;\n";
    s += kw_vs_out(d); s += " vec2 v_uv;\n";
    s += kw_vs_out(d); s += " vec4 v_color;\n";
    s += "void main() {\n"
         "    v_uv = a_uv;\n"
         "    v_color = a_color;\n"
         "    gl_Position = u_mvp * vec4(a_pos, 0.0, 1.0);\n"
         "}\n";
    return s;
}

std::string make_batch_fs(ShaderDialect d) {
    std::string s = fs_header(d);
    s += kw_fs_in(d); s += " vec2 v_uv;\n";
    s += kw_fs_in(d); s += " vec4 v_color;\n";
    s += "uniform sampler2D u_tex;\n"
         "uniform int u_mode;\n" // 0=solid, 1=premultiplied rgba tex, 2=single-channel alpha glyph
         "void main() {\n"
         "    vec4 c = vec4(v_color.rgb * v_color.a, v_color.a);\n"
         "    if (u_mode == 1) {\n"
         "        c *= "; s += kw_tex2d(d); s += "(u_tex, v_uv);\n"
         "    } else if (u_mode == 2) {\n"
         "        c *= "; s += kw_tex2d(d); s += "(u_tex, v_uv).r;\n"
         "    }\n"
         "    "; s += kw_fout(d); s += " = c;\n"
         "}\n";
    return s;
}

// Shared Unit-Quad Vertex Shader for SDF, Gradient, Composite, Blur, YUV
std::string make_quad_vs(ShaderDialect d) {
    std::string s = vs_header(d);
    s += kw_vs_in(d);  s += " vec2 a_unit;\n"; // [0,1] x [0,1]
    s += "uniform mat4 u_mvp;\n"
         "uniform vec4 u_quad_rect;\n" // (x, y, w, h) in pixel coords
         "uniform vec4 u_uv_rect;\n"   // (u0, v0, u1, v1)
         "uniform vec2 u_box_origin;\n" // top-left of logical box in pixel coords
         "uniform vec2 u_box_center;\n"; // center of logical box in pixel coords
    s += kw_vs_out(d); s += " vec2 v_uv;\n";
    s += kw_vs_out(d); s += " vec2 v_local;\n";  // pixel coords from logical box top-left
    s += kw_vs_out(d); s += " vec2 v_center;\n"; // pixel coords from logical box center
    s += "void main() {\n"
         "    vec2 pos = u_quad_rect.xy + a_unit * u_quad_rect.zw;\n"
         "    v_uv = mix(u_uv_rect.xy, u_uv_rect.zw, a_unit);\n"
         "    v_local = pos - u_box_origin;\n"
         "    v_center = pos - u_box_center;\n"
         "    gl_Position = u_mvp * vec4(pos, 0.0, 1.0);\n"
         "}\n";
    return s;
}

// 2. GPU SDF 2D Primitive Shader (fill rounded rect, 4-side rounded border, 2D Gaussian box-shadow)
std::string make_sdf_fs(ShaderDialect d) {
    std::string s = fs_header(d);
    s += kw_fs_in(d); s += " vec2 v_uv;\n";
    s += kw_fs_in(d); s += " vec2 v_local;\n";
    s += kw_fs_in(d); s += " vec2 v_center;\n";
    s += "uniform int  u_kind;\n"        // 0=fill, 1=border, 2=shadow
         "uniform vec2 u_half_size;\n"
         "uniform vec4 u_radii;\n"       // (tl, tr, br, bl)
         "uniform vec4 u_color_t;\n"     // primary fill/shadow color OR top border color
         "uniform vec4 u_color_r;\n"
         "uniform vec4 u_color_b;\n"
         "uniform vec4 u_color_l;\n"
         "uniform vec4 u_border_w;\n"    // (bt, br, bb, bl)
         "uniform vec2 u_inner_off;\n"   // inner box center offset for border
         "uniform vec2 u_inner_half;\n"  // inner box half-size (border or shadow)
         "uniform vec4 u_inner_radii;\n" // inner box radii (border or shadow)
         "uniform float u_sigma;\n"      // Gaussian sigma for shadow
         "uniform int   u_inset;\n"      // 0=outset shadow, 1=inset shadow
         "uniform float u_opacity;\n";
    s += kGlslSdfHelper;
    s += "float erf_approx(float x) {\n"
         "    float sg = (x < 0.0) ? -1.0 : 1.0;\n"
         "    float a = abs(x);\n"
         "    float t = 1.0 + a * (0.278393 + a * (0.230389 + a * (0.000972 + a * 0.078108)));\n"
         "    float t2 = t * t;\n"
         "    return sg * (1.0 - 1.0 / (t2 * t2));\n"
         "}\n"
         "float eval_rounded_gaussian(vec2 p, vec2 hs, vec4 rad, float sigma) {\n"
         "    if (hs.x <= 0.0 || hs.y <= 0.0) return 0.0;\n"
         "    if (sigma < 0.5) {\n"
         "        float d = sd_rounded_box(p, hs, rad);\n"
         "        float aa = max(fwidth(d), 0.5);\n"
         "        return 1.0 - smoothstep(-0.5 * aa, 0.5 * aa, d);\n"
         "    }\n"
         "    float low = p.y - hs.y;\n"
         "    float high = p.y + hs.y;\n"
         "    float y_start = clamp(-3.0 * sigma, low, high);\n"
         "    float y_end = clamp(3.0 * sigma, low, high);\n"
         "    float span = y_end - y_start;\n"
         "    if (span <= 1e-4) return 0.0;\n"
         "    float step_y = span / 6.0;\n"
         "    float inv_s2 = 0.70710678 / sigma;\n"
         "    float inv_2s2 = 0.5 / (sigma * sigma);\n"
         "    float gauss_norm = 0.39894228 / sigma;\n"
         "    float acc = 0.0;\n"
         "    for (int k = 0; k < 6; ++k) {\n"
         "        float dy = y_start + (float(k) + 0.5) * step_y;\n"
         "        float sy = p.y - dy;\n"
         "        float rl = (sy < 0.0) ? rad.x : rad.w;\n"
         "        float rr = (sy < 0.0) ? rad.y : rad.z;\n"
         "        rl = min(rl, min(hs.x, hs.y));\n"
         "        rr = min(rr, min(hs.x, hs.y));\n"
         "        float yl = max(0.0, abs(sy) - (hs.y - rl));\n"
         "        float yr = max(0.0, abs(sy) - (hs.y - rr));\n"
         "        float xl = -hs.x + rl - sqrt(max(0.0, rl * rl - yl * yl));\n"
         "        float xr =  hs.x - rr + sqrt(max(0.0, rr * rr - yr * yr));\n"
         "        if (xr > xl) {\n"
         "            float hx = 0.5 * (erf_approx((xr - p.x) * inv_s2) - erf_approx((xl - p.x) * inv_s2));\n"
         "            float wy = exp(-dy * dy * inv_2s2) * gauss_norm * step_y;\n"
         "            acc += hx * wy;\n"
         "        }\n"
         "    }\n"
         "    return clamp(acc, 0.0, 1.0);\n"
         "}\n"
         "void main() {\n"
         "    vec4 out_col = vec4(0.0);\n"
         "    if (u_kind == 0) {\n"
         "        float d = sd_rounded_box(v_center, u_half_size, u_radii);\n"
         "        float aa = max(fwidth(d), 0.5);\n"
         "        float cov = 1.0 - smoothstep(-0.5 * aa, 0.5 * aa, d);\n"
         "        out_col = vec4(u_color_t.rgb, u_color_t.a * cov * u_opacity);\n"
         "    } else if (u_kind == 1) {\n"
         "        float d_out = sd_rounded_box(v_center, u_half_size, u_radii);\n"
         "        float aa_o = max(fwidth(d_out), 0.5);\n"
         "        float cov_o = 1.0 - smoothstep(-0.5 * aa_o, 0.5 * aa_o, d_out);\n"
         "        float cov_i = 0.0;\n"
         "        if (u_inner_half.x > 0.0 && u_inner_half.y > 0.0) {\n"
         "            float d_in = sd_rounded_box(v_center - u_inner_off, u_inner_half, u_inner_radii);\n"
         "            float aa_i = max(fwidth(d_in), 0.5);\n"
         "            cov_i = 1.0 - smoothstep(-0.5 * aa_i, 0.5 * aa_i, d_in);\n"
         "        }\n"
         "        float cov = clamp(cov_o - cov_i, 0.0, 1.0);\n"
         "        // Exact CSS mitered 4-side border color selection weighted by side widths\n"
         "        float dt = (u_border_w.x > 0.0) ? ((u_half_size.y + v_center.y) / u_border_w.x) : 1e6;\n"
         "        float dr = (u_border_w.y > 0.0) ? ((u_half_size.x - v_center.x) / u_border_w.y) : 1e6;\n"
         "        float db = (u_border_w.z > 0.0) ? ((u_half_size.y - v_center.y) / u_border_w.z) : 1e6;\n"
         "        float dl = (u_border_w.w > 0.0) ? ((u_half_size.x + v_center.x) / u_border_w.w) : 1e6;\n"
         "        vec4 bc = u_color_t;\n"
         "        float dmin = dt;\n"
         "        if (dr < dmin) { dmin = dr; bc = u_color_r; }\n"
         "        if (db < dmin) { dmin = db; bc = u_color_b; }\n"
         "        if (dl < dmin) { bc = u_color_l; }\n"
         "        out_col = vec4(bc.rgb, bc.a * cov * u_opacity);\n"
         "    } else {\n"
         "        float sh_alpha = 0.0;\n"
         "        if (u_inset == 0) {\n"
         "            sh_alpha = eval_rounded_gaussian(v_center, u_inner_half, u_inner_radii, u_sigma);\n"
         "        } else {\n"
         "            float d_box = sd_rounded_box(v_center, u_half_size, u_radii);\n"
         "            float aa_b = max(fwidth(d_box), 0.5);\n"
         "            float box_cov = 1.0 - smoothstep(-0.5 * aa_b, 0.5 * aa_b, d_box);\n"
         "            float hole_cov = eval_rounded_gaussian(v_center - u_inner_off, u_inner_half, u_inner_radii, u_sigma);\n"
         "            sh_alpha = box_cov * (1.0 - hole_cov);\n"
         "        }\n"
         "        out_col = vec4(u_color_t.rgb, u_color_t.a * sh_alpha * u_opacity);\n"
         "    }\n"
         "    "; s += kw_fout(d); s += " = vec4(out_col.rgb * out_col.a, out_col.a);\n"
         "}\n";
    return s;
}

// 3. GPU Analytical Gradient Shader (Linear / Radial / Conic, 16 stops, repeating, SDF clip)
std::string make_gradient_fs(ShaderDialect d) {
    std::string s = fs_header(d);
    s += kw_fs_in(d); s += " vec2 v_uv;\n";
    s += kw_fs_in(d); s += " vec2 v_local;\n";
    s += kw_fs_in(d); s += " vec2 v_center;\n";
    s += "uniform int   u_kind;\n"       // 0=linear, 1=radial, 2=conic
         "uniform int   u_repeating;\n"
         "uniform vec4  u_geom;\n"       // linear: (x0,y0,x1,y1), radial: (cx,cy,rx,ry), conic: (cx,cy,start_rad,0)
         "uniform int   u_stop_count;\n"
         "uniform vec4  u_stop_colors[16];\n"
         "uniform float u_stop_pos[16];\n"
         "uniform vec2  u_half_size;\n"
         "uniform vec4  u_radii;\n"
         "uniform int   u_has_radii;\n"
         "uniform float u_opacity;\n";
    s += kGlslSdfHelper;
    s += "void main() {\n"
         "    float t = 0.0;\n"
         "    if (u_kind == 0) {\n"
         "        vec2 d = u_geom.zw - u_geom.xy;\n"
         "        float len2 = max(dot(d, d), 1e-6);\n"
         "        t = dot(v_local - u_geom.xy, d) / len2;\n"
         "    } else if (u_kind == 1) {\n"
         "        vec2 rad = max(u_geom.zw, vec2(1e-4));\n"
         "        t = length((v_local - u_geom.xy) / rad);\n"
         "    } else {\n"
         "        vec2 dp = v_local - u_geom.xy;\n"
         "        float ang = atan(dp.x, -dp.y) - u_geom.z;\n"
         "        t = fract(ang * 0.15915494309189535);\n" // 1 / (2*pi)
         "    }\n"
         "    if (u_repeating != 0 && u_stop_count >= 2) {\n"
         "        float s0 = u_stop_pos[0];\n"
         "        float s1 = u_stop_pos[u_stop_count - 1];\n"
         "        float period = s1 - s0;\n"
         "        if (period > 1e-4) {\n"
         "            t = s0 + mod(t - s0, period);\n"
         "        }\n"
         "    }\n"
         "    vec4 col = u_stop_colors[0];\n"
         "    for (int i = 0; i < 15; ++i) {\n"
         "        if (i + 1 >= u_stop_count) break;\n"
         "        float p0 = u_stop_pos[i];\n"
         "        float p1 = u_stop_pos[i + 1];\n"
         "        float span = max(p1 - p0, 1e-5);\n"
         "        float f = clamp((t - p0) / span, 0.0, 1.0);\n"
         "        col = mix(col, mix(u_stop_colors[i], u_stop_colors[i + 1], f), step(p0, t));\n"
         "    }\n"
         "    float cov = 1.0;\n"
         "    if (u_has_radii != 0) {\n"
         "        float sd = sd_rounded_box(v_center, u_half_size, u_radii);\n"
         "        float aa = max(fwidth(sd), 0.5);\n"
         "        cov = 1.0 - smoothstep(-0.5 * aa, 0.5 * aa, sd);\n"
         "    }\n"
                  "    "; s += kw_fout(d); s += " = col * (cov * u_opacity);\n"
         "}\n";
    return s;
}

// 4. Unified Texture Compositor + CSS Color-Matrix Filter + SDF Rounded Clip
std::string make_tex_composite_fs(ShaderDialect d) {
    std::string s = fs_header(d);
    s += kw_fs_in(d); s += " vec2 v_uv;\n";
    s += kw_fs_in(d); s += " vec2 v_local;\n";
    s += kw_fs_in(d); s += " vec2 v_center;\n";
    s += "uniform sampler2D u_tex;\n"
         "uniform mat4  u_color_mat;\n"
         "uniform vec4  u_color_bias;\n"
         "uniform int   u_use_filter;\n"
         "uniform int   u_premultiplied;\n"
         "uniform vec2  u_half_size;\n"
         "uniform vec4  u_radii;\n"
         "uniform int   u_has_radii;\n"
         "uniform float u_opacity;\n";
    s += kGlslSdfHelper;
    s += "void main() {\n"
         "    vec4 col = "; s += kw_tex2d(d); s += "(u_tex, v_uv);\n"
         "    if (u_premultiplied != 0 && col.a > 1e-4) {\n"
         "        col.rgb = clamp(col.rgb / col.a, 0.0, 1.0);\n"
         "    }\n"
         "    if (u_use_filter != 0) {\n"
         "        col = clamp(u_color_mat * col + u_color_bias, 0.0, 1.0);\n"
         "    }\n"
         "    float cov = 1.0;\n"
         "    if (u_has_radii != 0) {\n"
         "        float sd = sd_rounded_box(v_center, u_half_size, u_radii);\n"
         "        float aa = max(fwidth(sd), 0.5);\n"
         "        cov = 1.0 - smoothstep(-0.5 * aa, 0.5 * aa, sd);\n"
         "    }\n"
         "    col.a *= cov * u_opacity;\n"
         "    "; s += kw_fout(d); s += " = vec4(col.rgb * col.a, col.a);\n"
         "}\n";
    return s;
}

// Texture blended with a copy of the framebuffer (Compositing 1); u_mode is a BlendMode
std::string make_blend_fs(ShaderDialect d) {
    std::string s = fs_header(d);
    s += kw_fs_in(d); s += " vec2 v_uv;\n";
    s += "uniform sampler2D u_tex;\n"
         "uniform sampler2D u_backdrop;\n"
         "uniform vec4  u_region;\n" // origin of the copy in window pixels, 1 / texture size
         "uniform int   u_mode;\n"
         "uniform float u_opacity;\n"
         "float lum(vec3 c) { return dot(c, vec3(0.3, 0.59, 0.11)); }\n"
         "float sat(vec3 c) { return max(c.r, max(c.g, c.b)) - min(c.r, min(c.g, c.b)); }\n"
         "vec3 set_lum(vec3 c, float l) {\n"
         "    c += vec3(l - lum(c));\n"
         "    float n = min(c.r, min(c.g, c.b));\n"
         "    float x = max(c.r, max(c.g, c.b));\n"
         "    if (n < 0.0 && l > n) c = vec3(l) + (c - vec3(l)) * l / (l - n);\n"
         "    if (x > 1.0 && x > l) c = vec3(l) + (c - vec3(l)) * (1.0 - l) / (x - l);\n"
         "    return c;\n"
         "}\n"
         "vec3 set_sat(vec3 c, float s) {\n"
         "    float d = sat(c);\n"
         "    return d > 0.0 ? (c - vec3(min(c.r, min(c.g, c.b)))) * s / d : vec3(0.0);\n"
         "}\n"
         "float hard_light(float b, float s) {\n"
         "    return s <= 0.5 ? b * 2.0 * s : b + (2.0 * s - 1.0) - b * (2.0 * s - 1.0);\n"
         "}\n"
         "float channel(float b, float s) {\n"
         "    if (u_mode == 1) return b * s;\n"
         "    if (u_mode == 2) return b + s - b * s;\n"
         "    if (u_mode == 3) return hard_light(s, b);\n"
         "    if (u_mode == 4) return min(b, s);\n"
         "    if (u_mode == 5) return max(b, s);\n"
         "    if (u_mode == 6) return b <= 0.0 ? 0.0 : (s >= 1.0 ? 1.0 : min(1.0, b / (1.0 - s)));\n"
         "    if (u_mode == 7) return b >= 1.0 ? 1.0 : (s <= 0.0 ? 0.0 : 1.0 - min(1.0, (1.0 - b) / s));\n"
         "    if (u_mode == 8) return hard_light(b, s);\n"
         "    if (u_mode == 9) {\n"
         "        if (s <= 0.5) return b - (1.0 - 2.0 * s) * b * (1.0 - b);\n"
         "        float d = b <= 0.25 ? ((16.0 * b - 12.0) * b + 4.0) * b : sqrt(b);\n"
         "        return b + (2.0 * s - 1.0) * (d - b);\n"
         "    }\n"
         "    if (u_mode == 10) return abs(b - s);\n"
         "    if (u_mode == 11) return b + s - 2.0 * b * s;\n"
         "    return s;\n"
         "}\n"
         "void main() {\n"
         "    vec4 src = "; s += kw_tex2d(d); s += "(u_tex, v_uv) * u_opacity;\n"
         "    vec4 dst = "; s += kw_tex2d(d); s += "(u_backdrop, (gl_FragCoord.xy - u_region.xy) * u_region.zw);\n"
         "    if (u_mode == 16) {\n"
         "        "; s += kw_fout(d); s += " = min(src + dst, vec4(1.0));\n"
         "        return;\n"
         "    }\n"
         "    vec3 cs = src.a > 0.0 ? min(src.rgb / src.a, vec3(1.0)) : vec3(0.0);\n"
         "    vec3 cb = dst.a > 0.0 ? min(dst.rgb / dst.a, vec3(1.0)) : vec3(0.0);\n"
         "    vec3 o;\n"
         "    if (u_mode == 12) o = set_lum(set_sat(cs, sat(cb)), lum(cb));\n"
         "    else if (u_mode == 13) o = set_lum(set_sat(cb, sat(cs)), lum(cb));\n"
         "    else if (u_mode == 14) o = set_lum(cs, lum(cb));\n"
         "    else if (u_mode == 15) o = set_lum(cb, lum(cs));\n"
         "    else o = vec3(channel(cb.r, cs.r), channel(cb.g, cs.g), channel(cb.b, cs.b));\n"
         "    vec3 rgb = src.rgb * (1.0 - dst.a) + dst.rgb * (1.0 - src.a) + src.a * dst.a * o;\n"
         "    "; s += kw_fout(d); s += " = vec4(rgb, src.a + dst.a - src.a * dst.a);\n"
         "}\n";
    return s;
}

// 5a. Two-Pass Separable Gaussian Blur Fragment Shader (9 bilinear-merged taps)
std::string make_blur_fs(ShaderDialect d) {
    std::string s = fs_header(d);
    s += kw_fs_in(d); s += " vec2 v_uv;\n";
    s += kw_fs_in(d); s += " vec2 v_local;\n";
    s += kw_fs_in(d); s += " vec2 v_center;\n";
    s += "uniform sampler2D u_tex;\n"
         "uniform vec2  u_step;\n"       // (1/tex_w, 0) for H-pass, (0, 1/tex_h) for V-pass
         "uniform vec4  u_uv_bounds;\n"  // (u_min, v_min, u_max, v_max)
         "uniform int   u_tap_count;\n"  // 1..9
         "uniform float u_offsets[9];\n"
         "uniform float u_weights[9];\n"
         "void main() {\n"
         "    vec2 uv0 = clamp(v_uv, u_uv_bounds.xy, u_uv_bounds.zw);\n"
         "    vec4 acc = "; s += kw_tex2d(d); s += "(u_tex, uv0) * u_weights[0];\n"
         "    for (int i = 1; i < 9; ++i) {\n"
         "        if (i >= u_tap_count) break;\n"
         "        vec2 d_uv = u_step * u_offsets[i];\n"
         "        vec2 uvp = clamp(v_uv + d_uv, u_uv_bounds.xy, u_uv_bounds.zw);\n"
         "        vec2 uvn = clamp(v_uv - d_uv, u_uv_bounds.xy, u_uv_bounds.zw);\n"
         "        acc += ("; s += kw_tex2d(d); s += "(u_tex, uvp) + "; s += kw_tex2d(d); s += "(u_tex, uvn)) * u_weights[i];\n"
         "    }\n"
         "    "; s += kw_fout(d); s += " = acc;\n"
         "}\n";
    return s;
}

// 5b. GL 4.3 Compute Shader Fast Path for Separable Gaussian Blur
constexpr const char* kBlurComputeGlsl =
    "#version 430 core\n"
    "layout(local_size_x = 16, local_size_y = 16) in;\n"
    "uniform sampler2D u_tex;\n"
    "layout(rgba8, binding = 0) writeonly uniform image2D u_dst;\n"
    "uniform vec2  u_inv_tex;\n"
    "uniform vec2  u_step;\n"
    "uniform vec4  u_uv_bounds;\n"
    "uniform vec2  u_dst_size;\n"
    "uniform int   u_tap_count;\n"
    "uniform float u_offsets[9];\n"
    "uniform float u_weights[9];\n"
    "void main() {\n"
    "    ivec2 gid = ivec2(gl_GlobalInvocationID.xy);\n"
    "    if (float(gid.x) >= u_dst_size.x || float(gid.y) >= u_dst_size.y) return;\n"
    "    vec2 uv = (vec2(gid) + vec2(0.5)) * u_inv_tex;\n"
    "    vec2 uv0 = clamp(uv, u_uv_bounds.xy, u_uv_bounds.zw);\n"
    "    vec4 acc = texture(u_tex, uv0) * u_weights[0];\n"
    "    for (int i = 1; i < 9; ++i) {\n"
    "        if (i >= u_tap_count) break;\n"
    "        vec2 d_uv = u_step * u_offsets[i];\n"
    "        vec2 uvp = clamp(uv + d_uv, u_uv_bounds.xy, u_uv_bounds.zw);\n"
    "        vec2 uvn = clamp(uv - d_uv, u_uv_bounds.xy, u_uv_bounds.zw);\n"
    "        acc += (texture(u_tex, uvp) + texture(u_tex, uvn)) * u_weights[i];\n"
    "    }\n"
    "    imageStore(u_dst, gid, acc);\n"
    "}\n";

// 6. Planar YUV420p (I420) / NV12 -> RGB Video Compositor Shader
std::string make_yuv_fs(ShaderDialect d) {
    std::string s = fs_header(d);
    s += kw_fs_in(d); s += " vec2 v_uv;\n";
    s += kw_fs_in(d); s += " vec2 v_local;\n";
    s += kw_fs_in(d); s += " vec2 v_center;\n";
    s += "uniform sampler2D u_tex_y;\n"
         "uniform sampler2D u_tex_u;\n"
         "uniform sampler2D u_tex_v;\n"
         "uniform int   u_is_nv12;\n"    // 0=I420 (3 planes), 1=NV12 (Y + RG), 2=NV12 (Y + LA)
         "uniform mat3  u_yuv_mat;\n"
         "uniform vec3  u_yuv_offset;\n"
         "uniform vec2  u_half_size;\n"
         "uniform vec4  u_radii;\n"
         "uniform int   u_has_radii;\n"
         "uniform float u_opacity;\n";
    s += kGlslSdfHelper;
    s += "void main() {\n"
         "    float y_val = "; s += kw_tex2d(d); s += "(u_tex_y, v_uv).r;\n"
         "    float u_val = 0.5;\n"
         "    float v_val = 0.5;\n"
         "    if (u_is_nv12 == 0) {\n"
         "        u_val = "; s += kw_tex2d(d); s += "(u_tex_u, v_uv).r;\n"
         "        v_val = "; s += kw_tex2d(d); s += "(u_tex_v, v_uv).r;\n"
         "    } else if (u_is_nv12 == 1) {\n"
         "        vec2 uv_s = "; s += kw_tex2d(d); s += "(u_tex_u, v_uv).rg;\n"
         "        u_val = uv_s.x;\n"
         "        v_val = uv_s.y;\n"
         "    } else {\n"
         "        vec4 uv_s = "; s += kw_tex2d(d); s += "(u_tex_u, v_uv);\n"
         "        u_val = uv_s.r;\n"
         "        v_val = uv_s.a;\n"
         "    }\n"
         "    vec3 rgb = clamp(u_yuv_mat * (vec3(y_val, u_val, v_val) + u_yuv_offset), 0.0, 1.0);\n"
         "    float cov = 1.0;\n"
         "    if (u_has_radii != 0) {\n"
         "        float sd = sd_rounded_box(v_center, u_half_size, u_radii);\n"
         "        float aa = max(fwidth(sd), 0.5);\n"
         "        cov = 1.0 - smoothstep(-0.5 * aa, 0.5 * aa, sd);\n"
         "    }\n"
         "    "; s += kw_fout(d); s += " = vec4(rgb, 1.0) * (cov * u_opacity);\n"
         "}\n";
    return s;
}

// ============================================================================
// Math & Geometry Helpers
// ============================================================================

void make_ortho_top_left(int vw, int vh, float out[16]) {
    std::memset(out, 0, sizeof(float) * 16);
    const float w = static_cast<float>(std::max(1, vw));
    const float h = static_cast<float>(std::max(1, vh));
    out[0]  =  2.0f / w;
    out[5]  = -2.0f / h;
    out[10] = -1.0f;
    out[12] = -1.0f;
    out[13] =  1.0f;
    out[15] =  1.0f;
}

void mul_mat4(float dst[16], const float a[16], const float b[16]) {
    float r[16]{};
    for (int col = 0; col < 4; ++col) {
        for (int row = 0; row < 4; ++row) {
            float sum = 0.0f;
            for (int k = 0; k < 4; ++k) {
                sum += a[k * 4 + row] * b[col * 4 + k];
            }
            r[col * 4 + row] = sum;
        }
    }
    std::memcpy(dst, r, sizeof(r));
}

// CSS Backgrounds & Borders 3 §5.5 proportional corner-radius clamping.
CornerRadii clamp_css_radii(CornerRadii r, float w, float h) {
    r.tl = std::max(0.0f, r.tl);
    r.tr = std::max(0.0f, r.tr);
    r.br = std::max(0.0f, r.br);
    r.bl = std::max(0.0f, r.bl);
    float f = 1.0f;
    if (r.tl + r.tr > w && r.tl + r.tr > 0.0f) f = std::min(f, w / (r.tl + r.tr));
    if (r.bl + r.br > w && r.bl + r.br > 0.0f) f = std::min(f, w / (r.bl + r.br));
    if (r.tl + r.bl > h && r.tl + r.bl > 0.0f) f = std::min(f, h / (r.tl + r.bl));
    if (r.tr + r.br > h && r.tr + r.br > 0.0f) f = std::min(f, h / (r.tr + r.br));
    if (f < 1.0f) {
        r.tl *= f; r.tr *= f; r.br *= f; r.bl *= f;
    }
    return r;
}

// Compute bilinear-optimized separable Gaussian kernel taps (up to kMaxBlurTaps).
void compute_gaussian_taps(float sigma, int& out_count, float offsets[kMaxBlurTaps], float weights[kMaxBlurTaps]) {
    if (sigma < 0.25f) {
        out_count = 1;
        offsets[0] = 0.0f;
        weights[0] = 1.0f;
        return;
    }
    // Discrete Gaussian over [-16 .. +16], then merge pairs (2k-1, 2k) into bilinear taps
    constexpr int kMaxDiscrete = (kMaxBlurTaps - 1) * 2; // 16
    int radius = std::clamp(static_cast<int>(std::ceil(sigma * 3.0f)), 1, kMaxDiscrete);
    if ((radius & 1) != 0 && radius < kMaxDiscrete) ++radius;

    float g[kMaxDiscrete + 1]{};
    const float inv_2s2 = 0.5f / (sigma * sigma);
    float sum = 1.0f;
    g[0] = 1.0f;
    for (int i = 1; i <= radius; ++i) {
        g[i] = std::exp(-static_cast<float>(i * i) * inv_2s2);
        sum += 2.0f * g[i];
    }
    const float inv_sum = 1.0f / sum;
    for (int i = 0; i <= radius; ++i) g[i] *= inv_sum;

    offsets[0] = 0.0f;
    weights[0] = g[0];
    int n = 1;
    for (int i = 1; i <= radius && n < kMaxBlurTaps; i += 2) {
        const float w1 = g[i];
        const float w2 = (i + 1 <= radius) ? g[i + 1] : 0.0f;
        const float w = w1 + w2;
        if (w < 1e-5f) break;
        offsets[n] = (w1 * static_cast<float>(i) + w2 * static_cast<float>(i + 1)) / w;
        weights[n] = w;
        ++n;
    }
    out_count = n;
}

void build_yuv_matrix(GpuYuvMatrix matrix, bool full_range, float mat9[9], float offset3[3]) {
    // Column-major 3x3: rgb = mat3 * (yuv + offset)
    float y_scale = 1.0f;
    float c_scale = 1.0f;
    if (full_range) {
        offset3[0] = 0.0f;
        offset3[1] = -128.0f / 255.0f;
        offset3[2] = -128.0f / 255.0f;
    } else {
        offset3[0] = -16.0f / 255.0f;
        offset3[1] = -128.0f / 255.0f;
        offset3[2] = -128.0f / 255.0f;
        y_scale = 255.0f / 219.0f;
        c_scale = 255.0f / 224.0f;
    }

    float r_v = 0.0f, g_u = 0.0f, g_v = 0.0f, b_u = 0.0f;
    if (matrix == GpuYuvMatrix::Bt709) {
        r_v =  1.5748f * c_scale;
        g_u = -0.187324f * c_scale;
        g_v = -0.468124f * c_scale;
        b_u =  1.8556f * c_scale;
    } else {
        r_v =  1.402f * c_scale;
        g_u = -0.344136f * c_scale;
        g_v = -0.714136f * c_scale;
        b_u =  1.772f * c_scale;
    }

    // col 0 (Y), col 1 (U), col 2 (V)
    mat9[0] = y_scale; mat9[1] = y_scale; mat9[2] = y_scale;
    mat9[3] = 0.0f;    mat9[4] = g_u;     mat9[5] = b_u;
    mat9[6] = r_v;     mat9[7] = g_v;     mat9[8] = 0.0f;
}

// ============================================================================
// GL State Save / Restore Guard (coexists cleanly with GlRenderer & WebGL)
// ============================================================================

struct SavedGlState {
    GLint     program = 0;
    GLint     vao = 0;
    GLint     array_buf = 0;
    GLint     elem_buf = 0;
    GLint     active_tex = static_cast<GLint>(kGlTexture0);
    GLint     tex2d_0 = 0;
    GLint     fbo = 0;
    GLint     viewport[4] = {0, 0, 0, 0};
    GLint     scissor_box[4] = {0, 0, 0, 0};
    GLboolean scissor_en = GL_FALSE;
    GLboolean blend_en = GL_FALSE;
    GLint     blend_src_rgb = GL_SRC_ALPHA;
    GLint     blend_dst_rgb = GL_ONE_MINUS_SRC_ALPHA;
    GLint     blend_src_a = GL_SRC_ALPHA;
    GLint     blend_dst_a = GL_ONE_MINUS_SRC_ALPHA;
    GLboolean depth_en = GL_FALSE;
    GLboolean cull_en = GL_FALSE;
    bool      saved = false;

    void capture(const GlProcs& gl) {
        glGetIntegerv(kGlCurrentProgram, &program);
        if (gl.has_vao()) glGetIntegerv(kGlVertexArrayBinding, &vao);
        glGetIntegerv(kGlArrayBufferBinding, &array_buf);
        glGetIntegerv(kGlElementArrayBufferBinding, &elem_buf);
        glGetIntegerv(kGlActiveTexture, &active_tex);
        gl.ActiveTexture(kGlTexture0);
        glGetIntegerv(kGlTextureBinding2D, &tex2d_0);
        if (gl.has_fbo()) glGetIntegerv(kGlFramebufferBinding, &fbo);
        glGetIntegerv(GL_VIEWPORT, viewport);
        scissor_en = glIsEnabled(GL_SCISSOR_TEST);
        glGetIntegerv(GL_SCISSOR_BOX, scissor_box);
        blend_en = glIsEnabled(GL_BLEND);
        if (gl.BlendFuncSeparate) {
            glGetIntegerv(kGlBlendSrcRgb, &blend_src_rgb);
            glGetIntegerv(kGlBlendDstRgb, &blend_dst_rgb);
            glGetIntegerv(kGlBlendSrcAlpha, &blend_src_a);
            glGetIntegerv(kGlBlendDstAlpha, &blend_dst_a);
        } else {
            glGetIntegerv(GL_BLEND_SRC, &blend_src_rgb);
            glGetIntegerv(GL_BLEND_DST, &blend_dst_rgb);
            blend_src_a = blend_src_rgb;
            blend_dst_a = blend_dst_rgb;
        }
        depth_en = glIsEnabled(GL_DEPTH_TEST);
        cull_en = glIsEnabled(GL_CULL_FACE);
        saved = true;
    }

    void restore(const GlProcs& gl) {
        if (!saved) return;
        gl.UseProgram(static_cast<GLuint>(program));
        if (gl.has_vao()) {
            gl.BindVertexArray(static_cast<GLuint>(vao));
        } else {
            gl.DisableVertexAttribArray(0);
            gl.DisableVertexAttribArray(1);
            gl.DisableVertexAttribArray(2);
        }
        gl.BindBuffer(kGlArrayBuffer, static_cast<GLuint>(array_buf));
        gl.BindBuffer(kGlElementArrayBuffer, static_cast<GLuint>(elem_buf));
        gl.ActiveTexture(kGlTexture0);
        glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(tex2d_0));
        gl.ActiveTexture(static_cast<GLenum>(active_tex));
        if (gl.has_fbo()) gl.BindFramebuffer(kGlFramebuffer, static_cast<GLuint>(fbo));
        glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
        if (scissor_en) glEnable(GL_SCISSOR_TEST); else glDisable(GL_SCISSOR_TEST);
        glScissor(scissor_box[0], scissor_box[1], scissor_box[2], scissor_box[3]);
        if (blend_en) glEnable(GL_BLEND); else glDisable(GL_BLEND);
        if (gl.BlendFuncSeparate) {
            gl.BlendFuncSeparate(static_cast<GLenum>(blend_src_rgb),
                                 static_cast<GLenum>(blend_dst_rgb),
                                 static_cast<GLenum>(blend_src_a),
                                 static_cast<GLenum>(blend_dst_a));
        } else {
            glBlendFunc(static_cast<GLenum>(blend_src_rgb), static_cast<GLenum>(blend_dst_rgb));
        }
        if (depth_en) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST);
        if (cull_en) glEnable(GL_CULL_FACE); else glDisable(GL_CULL_FACE);
        saved = false;
    }
};

struct BatchProgLocs {
    GLuint prog = 0;
    GLint  mvp = -1, tex = -1, mode = -1;
};

struct SdfProgLocs {
    GLuint prog = 0;
    GLint  mvp = -1, quad_rect = -1, uv_rect = -1, box_origin = -1, box_center = -1;
    GLint  kind = -1, half_size = -1, radii = -1;
    GLint  color_t = -1, color_r = -1, color_b = -1, color_l = -1;
    GLint  border_w = -1, inner_off = -1, inner_half = -1, inner_radii = -1;
    GLint  sigma = -1, inset = -1, opacity = -1;
};

struct GradProgLocs {
    GLuint prog = 0;
    GLint  mvp = -1, quad_rect = -1, uv_rect = -1, box_origin = -1, box_center = -1;
    GLint  kind = -1, repeating = -1, geom = -1;
    GLint  stop_count = -1, stop_colors = -1, stop_pos = -1;
    GLint  half_size = -1, radii = -1, has_radii = -1, opacity = -1;
};

struct TexCompProgLocs {
    GLuint prog = 0;
    GLint  mvp = -1, quad_rect = -1, uv_rect = -1, box_origin = -1, box_center = -1;
    GLint  tex = -1, color_mat = -1, color_bias = -1, use_filter = -1, premultiplied = -1;
    GLint  half_size = -1, radii = -1, has_radii = -1, opacity = -1;
};

struct BlendProgLocs {
    GLuint prog = 0;
    GLint  mvp = -1, quad_rect = -1, uv_rect = -1;
    GLint  tex = -1, backdrop = -1, region = -1, mode = -1, opacity = -1;
};

struct BlurFragProgLocs {
    GLuint prog = 0;
    GLint  mvp = -1, quad_rect = -1, uv_rect = -1, box_origin = -1, box_center = -1;
    GLint  tex = -1, step = -1, uv_bounds = -1;
    GLint  tap_count = -1, offsets = -1, weights = -1;
};

struct BlurCompProgLocs {
    GLuint prog = 0;
    GLint  tex = -1, inv_tex = -1, step = -1, uv_bounds = -1, dst_size = -1;
    GLint  tap_count = -1, offsets = -1, weights = -1;
};

struct YuvProgLocs {
    GLuint prog = 0;
    GLint  mvp = -1, quad_rect = -1, uv_rect = -1, box_origin = -1, box_center = -1;
    GLint  tex_y = -1, tex_u = -1, tex_v = -1;
    GLint  is_nv12 = -1, yuv_mat = -1, yuv_offset = -1;
    GLint  half_size = -1, radii = -1, has_radii = -1, opacity = -1;
};

struct YuvVideoSlot {
    GLuint       tex_y = 0;
    GLuint       tex_u = 0;
    GLuint       tex_v = 0;
    int          width = 0;
    int          height = 0;
    GpuYuvFormat format = GpuYuvFormat::I420;
    GpuYuvMatrix matrix = GpuYuvMatrix::Bt709;
    bool         full_range = false;
    uint64_t     last_used = 0;
};

} // namespace

// ============================================================================
// GlGpuAccel::Impl (OpenGL 3.3+ / 4.3 Implementation)
// ============================================================================

struct GlGpuAccel::Impl {
    GlProcs       gl;
    ShaderDialect dialect = ShaderDialect::None;
    int           glsl_ver = 0;
    bool          ready = false;
    bool          compute_supported = false;
    bool          compute_ok = false;
    std::string   error;
    std::string   cached_qvs;

    // Shader programs (p_batch & p_sdf compiled eagerly; rest compiled lazily on first use)
    BatchProgLocs    p_batch;
    SdfProgLocs      p_sdf;
    GradProgLocs     p_grad;
    TexCompProgLocs  p_comp;
    BlendProgLocs    p_blend;
    BlurFragProgLocs p_blur_f;
    BlurCompProgLocs p_blur_c;
    YuvProgLocs      p_yuv;
    bool             grad_attempted = false;
    bool             comp_attempted = false;
    bool             blend_attempted = false;
    bool             blur_f_attempted = false;
    bool             blur_c_attempted = false;
    bool             yuv_attempted = false;

    // Streaming VBO + EBO + VAO for batched quads & glyphs
    GLuint                 batch_vao = 0;
    GLuint                 batch_vbo = 0;
    GLuint                 batch_ebo = 0;
    int                    ring_quad_cursor = 0;
    std::vector<BatchVert> batch_verts;
    GLuint                 batch_tex = 0;
    int                    batch_mode = 0; // 0=solid, 1=rgba, 2=r8 glyph

    // Static unit-quad VBO + VAO for SDF, gradient, composite, blur, YUV
    GLuint quad_vao = 0;
    GLuint quad_vbo = 0;

    // Reusable FBO ping-pong pair + backdrop capture texture
    GLuint fbo_a = 0, fbo_b = 0;
    GLuint blur_tex_a = 0, blur_tex_b = 0;
    int    blur_alloc_w = 0, blur_alloc_h = 0;
    GLuint capture_tex = 0;
    int    capture_alloc_w = 0, capture_alloc_h = 0;

    // YUV video texture cache (per video_key)
    std::unordered_map<uint64_t, YuvVideoSlot> yuv_slots;
    std::vector<uint8_t>                       yuv_pack_scratch;
    uint64_t                                   yuv_lru_tick = 0;

    // Active frame state
    bool         in_frame = false;
    bool         frame_restore_state = false;
    SavedGlState frame_saved;
    int          vp_w = 1, vp_h = 1;
    float        proj_ortho[16]{};
    bool         has_xform = false;
    float        xform_mat[16]{};
    float        mvp_mat[16]{};

    // Tracked GL state cache to eliminate redundant driver calls between primitives
    bool   cur_prog_valid = false;
    GLuint cur_prog = 0;
    bool   cur_vao_valid = false;
    GLuint cur_vao = 0;
    bool   cur_tex0_valid = false;
    GLuint cur_tex0 = 0;
    bool   cur_scissor_valid = false;
    bool   cur_scissor_en = false;
    int    cur_sc_x = 0, cur_sc_y = 0, cur_sc_w = 0, cur_sc_h = 0;

    void invalidate_state_cache() {
        cur_prog_valid = false;
        cur_vao_valid = false;
        cur_tex0_valid = false;
        cur_scissor_valid = false;
    }

    void use_program(GLuint prog) {
        if (!cur_prog_valid || cur_prog != prog) {
            gl.UseProgram(prog);
            cur_prog = prog;
            cur_prog_valid = true;
        }
    }

    void bind_vao(GLuint vao) {
        if (!cur_vao_valid || cur_vao != vao) {
            gl.BindVertexArray(vao);
            cur_vao = vao;
            cur_vao_valid = true;
        }
    }

    void bind_tex0(GLuint tex) {
        if (!cur_tex0_valid || cur_tex0 != tex) {
            gl.ActiveTexture(kGlTexture0);
            glBindTexture(GL_TEXTURE_2D, tex);
            cur_tex0 = tex;
            cur_tex0_valid = true;
        }
    }

    struct AutoScope {
        Impl*        self = nullptr;
        SavedGlState saved;
        bool         active = false;

        explicit AutoScope(Impl* s) : self(s) {
            if (!self->in_frame) {
                saved.capture(self->gl);
                self->invalidate_state_cache();
                self->vp_w = std::max(1, static_cast<int>(saved.viewport[2]));
                self->vp_h = std::max(1, static_cast<int>(saved.viewport[3]));
                self->recompute_mvp();
                glDisable(GL_DEPTH_TEST);
                glDisable(GL_CULL_FACE);
                glEnable(GL_BLEND);
                if (self->gl.BlendFuncSeparate) {
                    self->gl.BlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC_ALPHA,
                                               GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
                } else {
                    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
                }
                active = true;
            }
        }
        ~AutoScope() {
            if (active) {
                self->flush_batch();
                saved.restore(self->gl);
                self->invalidate_state_cache();
            }
        }
    };

    void recompute_mvp() {
        make_ortho_top_left(vp_w, vp_h, proj_ortho);
        if (has_xform) {
            mul_mat4(mvp_mat, proj_ortho, xform_mat);
        } else {
            std::memcpy(mvp_mat, proj_ortho, sizeof(mvp_mat));
        }
    }

    GLuint compile_shader(GLenum stage, const std::string& src) {
        GLuint sh = gl.CreateShader(stage);
        if (!sh) {
            error = "glCreateShader returned 0";
            return 0;
        }
        const char* cstr = src.c_str();
        const GLint len = static_cast<GLint>(src.size());
        gl.ShaderSource(sh, 1, &cstr, &len);
        gl.CompileShader(sh);
        GLint ok = 0;
        gl.GetShaderiv(sh, kGlCompileStatus, &ok);
        if (!ok) {
            char log[512]{};
            GLsizei out_len = 0;
            gl.GetShaderInfoLog(sh, static_cast<GLsizei>(sizeof(log) - 1), &out_len, log);
            error.assign(log, static_cast<size_t>(std::max<GLsizei>(0, out_len)));
            gl.DeleteShader(sh);
            return 0;
        }
        return sh;
    }

    GLuint link_graphics_program(const std::string& vs_src, const std::string& fs_src,
                                 const char* const* attribs, int attrib_count) {
        GLuint vs = compile_shader(kGlVertexShader, vs_src);
        if (!vs) return 0;
        GLuint fs = compile_shader(kGlFragmentShader, fs_src);
        if (!fs) {
            gl.DeleteShader(vs);
            return 0;
        }
        GLuint prog = gl.CreateProgram();
        if (!prog) {
            gl.DeleteShader(vs);
            gl.DeleteShader(fs);
            error = "glCreateProgram returned 0";
            return 0;
        }
        gl.AttachShader(prog, vs);
        gl.AttachShader(prog, fs);
        for (int i = 0; i < attrib_count; ++i) {
            gl.BindAttribLocation(prog, static_cast<GLuint>(i), attribs[i]);
        }
        if (dialect != ShaderDialect::Glsl120 && gl.BindFragDataLocation) {
            gl.BindFragDataLocation(prog, 0, "frag_color");
        }
        gl.LinkProgram(prog);
        gl.DeleteShader(vs);
        gl.DeleteShader(fs);

        GLint ok = 0;
        gl.GetProgramiv(prog, kGlLinkStatus, &ok);
        if (!ok) {
            char log[512]{};
            GLsizei out_len = 0;
            gl.GetProgramInfoLog(prog, static_cast<GLsizei>(sizeof(log) - 1), &out_len, log);
            error.assign(log, static_cast<size_t>(std::max<GLsizei>(0, out_len)));
            gl.DeleteProgram(prog);
            return 0;
        }
        return prog;
    }

    GLuint build_compute_program(const char* cs_src) {
        if (!gl.has_compute_procs()) return 0;
        GLuint cs = compile_shader(kGlComputeShader, cs_src);
        if (!cs) return 0;
        GLuint prog = gl.CreateProgram();
        if (!prog) {
            gl.DeleteShader(cs);
            return 0;
        }
        gl.AttachShader(prog, cs);
        gl.LinkProgram(prog);
        gl.DeleteShader(cs);
        GLint ok = 0;
        gl.GetProgramiv(prog, kGlLinkStatus, &ok);
        if (!ok) {
            gl.DeleteProgram(prog);
            return 0;
        }
        return prog;
    }

    bool build_core_programs(ShaderDialect d) {
        dialect = d;
        const char* batch_attribs[3] = {"a_pos", "a_uv", "a_color"};
        const char* quad_attribs[1]  = {"a_unit"};

        p_batch.prog = link_graphics_program(make_batch_vs(d), make_batch_fs(d), batch_attribs, 3);
        if (!p_batch.prog) return false;

        cached_qvs = make_quad_vs(d);
        p_sdf.prog = link_graphics_program(cached_qvs, make_sdf_fs(d), quad_attribs, 1);
        if (!p_sdf.prog) {
            destroy_programs();
            return false;
        }

        // Resolve core uniform locations once at init
        p_batch.mvp  = gl.GetUniformLocation(p_batch.prog, "u_mvp");
        p_batch.tex  = gl.GetUniformLocation(p_batch.prog, "u_tex");
        p_batch.mode = gl.GetUniformLocation(p_batch.prog, "u_mode");

        p_sdf.mvp         = gl.GetUniformLocation(p_sdf.prog, "u_mvp");
        p_sdf.quad_rect   = gl.GetUniformLocation(p_sdf.prog, "u_quad_rect");
        p_sdf.uv_rect     = gl.GetUniformLocation(p_sdf.prog, "u_uv_rect");
        p_sdf.box_origin  = gl.GetUniformLocation(p_sdf.prog, "u_box_origin");
        p_sdf.box_center  = gl.GetUniformLocation(p_sdf.prog, "u_box_center");
        p_sdf.kind        = gl.GetUniformLocation(p_sdf.prog, "u_kind");
        p_sdf.half_size   = gl.GetUniformLocation(p_sdf.prog, "u_half_size");
        p_sdf.radii       = gl.GetUniformLocation(p_sdf.prog, "u_radii");
        p_sdf.color_t     = gl.GetUniformLocation(p_sdf.prog, "u_color_t");
        p_sdf.color_r     = gl.GetUniformLocation(p_sdf.prog, "u_color_r");
        p_sdf.color_b     = gl.GetUniformLocation(p_sdf.prog, "u_color_b");
        p_sdf.color_l     = gl.GetUniformLocation(p_sdf.prog, "u_color_l");
        p_sdf.border_w    = gl.GetUniformLocation(p_sdf.prog, "u_border_w");
        p_sdf.inner_off   = gl.GetUniformLocation(p_sdf.prog, "u_inner_off");
        p_sdf.inner_half  = gl.GetUniformLocation(p_sdf.prog, "u_inner_half");
        p_sdf.inner_radii = gl.GetUniformLocation(p_sdf.prog, "u_inner_radii");
        p_sdf.sigma       = gl.GetUniformLocation(p_sdf.prog, "u_sigma");
        p_sdf.inset       = gl.GetUniformLocation(p_sdf.prog, "u_inset");
        p_sdf.opacity     = gl.GetUniformLocation(p_sdf.prog, "u_opacity");
        return true;
    }

    bool ensure_grad_program() {
        if (p_grad.prog) return true;
        if (grad_attempted) return false;
        grad_attempted = true;
        const char* quad_attribs[1] = {"a_unit"};
        p_grad.prog = link_graphics_program(cached_qvs, make_gradient_fs(dialect), quad_attribs, 1);
        if (!p_grad.prog) return false;
        p_grad.mvp         = gl.GetUniformLocation(p_grad.prog, "u_mvp");
        p_grad.quad_rect   = gl.GetUniformLocation(p_grad.prog, "u_quad_rect");
        p_grad.uv_rect     = gl.GetUniformLocation(p_grad.prog, "u_uv_rect");
        p_grad.box_origin  = gl.GetUniformLocation(p_grad.prog, "u_box_origin");
        p_grad.box_center  = gl.GetUniformLocation(p_grad.prog, "u_box_center");
        p_grad.kind        = gl.GetUniformLocation(p_grad.prog, "u_kind");
        p_grad.repeating   = gl.GetUniformLocation(p_grad.prog, "u_repeating");
        p_grad.geom        = gl.GetUniformLocation(p_grad.prog, "u_geom");
        p_grad.stop_count  = gl.GetUniformLocation(p_grad.prog, "u_stop_count");
        p_grad.stop_colors = gl.GetUniformLocation(p_grad.prog, "u_stop_colors");
        p_grad.stop_pos    = gl.GetUniformLocation(p_grad.prog, "u_stop_pos");
        p_grad.half_size   = gl.GetUniformLocation(p_grad.prog, "u_half_size");
        p_grad.radii       = gl.GetUniformLocation(p_grad.prog, "u_radii");
        p_grad.has_radii   = gl.GetUniformLocation(p_grad.prog, "u_has_radii");
        p_grad.opacity     = gl.GetUniformLocation(p_grad.prog, "u_opacity");
        return true;
    }

    bool ensure_comp_program() {
        if (p_comp.prog) return true;
        if (comp_attempted) return false;
        comp_attempted = true;
        const char* quad_attribs[1] = {"a_unit"};
        p_comp.prog = link_graphics_program(cached_qvs, make_tex_composite_fs(dialect), quad_attribs, 1);
        if (!p_comp.prog) return false;
        p_comp.mvp           = gl.GetUniformLocation(p_comp.prog, "u_mvp");
        p_comp.quad_rect     = gl.GetUniformLocation(p_comp.prog, "u_quad_rect");
        p_comp.uv_rect       = gl.GetUniformLocation(p_comp.prog, "u_uv_rect");
        p_comp.box_origin    = gl.GetUniformLocation(p_comp.prog, "u_box_origin");
        p_comp.box_center    = gl.GetUniformLocation(p_comp.prog, "u_box_center");
        p_comp.tex           = gl.GetUniformLocation(p_comp.prog, "u_tex");
        p_comp.color_mat     = gl.GetUniformLocation(p_comp.prog, "u_color_mat");
        p_comp.color_bias    = gl.GetUniformLocation(p_comp.prog, "u_color_bias");
        p_comp.use_filter    = gl.GetUniformLocation(p_comp.prog, "u_use_filter");
        p_comp.premultiplied = gl.GetUniformLocation(p_comp.prog, "u_premultiplied");
        p_comp.half_size     = gl.GetUniformLocation(p_comp.prog, "u_half_size");
        p_comp.radii         = gl.GetUniformLocation(p_comp.prog, "u_radii");
        p_comp.has_radii     = gl.GetUniformLocation(p_comp.prog, "u_has_radii");
        p_comp.opacity       = gl.GetUniformLocation(p_comp.prog, "u_opacity");
        return true;
    }

    bool ensure_blend_program() {
        if (p_blend.prog) return true;
        if (blend_attempted) return false;
        blend_attempted = true;
        const char* quad_attribs[1] = {"a_unit"};
        p_blend.prog = link_graphics_program(cached_qvs, make_blend_fs(dialect), quad_attribs, 1);
        if (!p_blend.prog) return false;
        p_blend.mvp       = gl.GetUniformLocation(p_blend.prog, "u_mvp");
        p_blend.quad_rect = gl.GetUniformLocation(p_blend.prog, "u_quad_rect");
        p_blend.uv_rect   = gl.GetUniformLocation(p_blend.prog, "u_uv_rect");
        p_blend.tex       = gl.GetUniformLocation(p_blend.prog, "u_tex");
        p_blend.backdrop  = gl.GetUniformLocation(p_blend.prog, "u_backdrop");
        p_blend.region    = gl.GetUniformLocation(p_blend.prog, "u_region");
        p_blend.mode      = gl.GetUniformLocation(p_blend.prog, "u_mode");
        p_blend.opacity   = gl.GetUniformLocation(p_blend.prog, "u_opacity");
        return true;
    }

    bool ensure_blur_programs() {
        if (compute_supported && !blur_c_attempted) {
            blur_c_attempted = true;
            p_blur_c.prog = build_compute_program(kBlurComputeGlsl);
            if (p_blur_c.prog) {
                p_blur_c.tex       = gl.GetUniformLocation(p_blur_c.prog, "u_tex");
                p_blur_c.inv_tex   = gl.GetUniformLocation(p_blur_c.prog, "u_inv_tex");
                p_blur_c.step      = gl.GetUniformLocation(p_blur_c.prog, "u_step");
                p_blur_c.uv_bounds = gl.GetUniformLocation(p_blur_c.prog, "u_uv_bounds");
                p_blur_c.dst_size  = gl.GetUniformLocation(p_blur_c.prog, "u_dst_size");
                p_blur_c.tap_count = gl.GetUniformLocation(p_blur_c.prog, "u_tap_count");
                p_blur_c.offsets   = gl.GetUniformLocation(p_blur_c.prog, "u_offsets");
                p_blur_c.weights   = gl.GetUniformLocation(p_blur_c.prog, "u_weights");
                compute_ok = true;
            }
        }
        if (compute_ok && p_blur_c.prog) return true;
        if (p_blur_f.prog) return true;
        if (blur_f_attempted) return false;
        blur_f_attempted = true;
        const char* quad_attribs[1] = {"a_unit"};
        p_blur_f.prog = link_graphics_program(cached_qvs, make_blur_fs(dialect), quad_attribs, 1);
        if (!p_blur_f.prog) return false;
        p_blur_f.mvp        = gl.GetUniformLocation(p_blur_f.prog, "u_mvp");
        p_blur_f.quad_rect  = gl.GetUniformLocation(p_blur_f.prog, "u_quad_rect");
        p_blur_f.uv_rect    = gl.GetUniformLocation(p_blur_f.prog, "u_uv_rect");
        p_blur_f.box_origin = gl.GetUniformLocation(p_blur_f.prog, "u_box_origin");
        p_blur_f.box_center = gl.GetUniformLocation(p_blur_f.prog, "u_box_center");
        p_blur_f.tex        = gl.GetUniformLocation(p_blur_f.prog, "u_tex");
        p_blur_f.step       = gl.GetUniformLocation(p_blur_f.prog, "u_step");
        p_blur_f.uv_bounds  = gl.GetUniformLocation(p_blur_f.prog, "u_uv_bounds");
        p_blur_f.tap_count  = gl.GetUniformLocation(p_blur_f.prog, "u_tap_count");
        p_blur_f.offsets    = gl.GetUniformLocation(p_blur_f.prog, "u_offsets");
        p_blur_f.weights    = gl.GetUniformLocation(p_blur_f.prog, "u_weights");
        return true;
    }

    bool ensure_yuv_program() {
        if (p_yuv.prog) return true;
        if (yuv_attempted) return false;
        yuv_attempted = true;
        const char* quad_attribs[1] = {"a_unit"};
        p_yuv.prog = link_graphics_program(cached_qvs, make_yuv_fs(dialect), quad_attribs, 1);
        if (!p_yuv.prog) return false;
        p_yuv.mvp        = gl.GetUniformLocation(p_yuv.prog, "u_mvp");
        p_yuv.quad_rect  = gl.GetUniformLocation(p_yuv.prog, "u_quad_rect");
        p_yuv.uv_rect    = gl.GetUniformLocation(p_yuv.prog, "u_uv_rect");
        p_yuv.box_origin = gl.GetUniformLocation(p_yuv.prog, "u_box_origin");
        p_yuv.box_center = gl.GetUniformLocation(p_yuv.prog, "u_box_center");
        p_yuv.tex_y      = gl.GetUniformLocation(p_yuv.prog, "u_tex_y");
        p_yuv.tex_u      = gl.GetUniformLocation(p_yuv.prog, "u_tex_u");
        p_yuv.tex_v      = gl.GetUniformLocation(p_yuv.prog, "u_tex_v");
        p_yuv.is_nv12    = gl.GetUniformLocation(p_yuv.prog, "u_is_nv12");
        p_yuv.yuv_mat    = gl.GetUniformLocation(p_yuv.prog, "u_yuv_mat");
        p_yuv.yuv_offset = gl.GetUniformLocation(p_yuv.prog, "u_yuv_offset");
        p_yuv.half_size  = gl.GetUniformLocation(p_yuv.prog, "u_half_size");
        p_yuv.radii      = gl.GetUniformLocation(p_yuv.prog, "u_radii");
        p_yuv.has_radii  = gl.GetUniformLocation(p_yuv.prog, "u_has_radii");
        p_yuv.opacity    = gl.GetUniformLocation(p_yuv.prog, "u_opacity");
        return true;
    }

    void destroy_programs() {
        auto del = [&](GLuint& p) {
            if (p && gl.DeleteProgram) { gl.DeleteProgram(p); }
            p = 0;
        };
        del(p_batch.prog);
        del(p_sdf.prog);
        del(p_grad.prog);
        del(p_comp.prog);
        del(p_blend.prog);
        del(p_blur_f.prog);
        del(p_blur_c.prog);
        del(p_yuv.prog);
        grad_attempted = false;
        comp_attempted = false;
        blend_attempted = false;
        blur_f_attempted = false;
        blur_c_attempted = false;
        yuv_attempted = false;
        compute_ok = false;
    }

    void bind_batch_attribs() {
        gl.BindBuffer(kGlArrayBuffer, batch_vbo);
        gl.BindBuffer(kGlElementArrayBuffer, batch_ebo);
        gl.EnableVertexAttribArray(0);
        gl.EnableVertexAttribArray(1);
        gl.EnableVertexAttribArray(2);
        gl.VertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, static_cast<GLsizei>(sizeof(BatchVert)),
                               reinterpret_cast<const void*>(offsetof(BatchVert, x)));
        gl.VertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, static_cast<GLsizei>(sizeof(BatchVert)),
                               reinterpret_cast<const void*>(offsetof(BatchVert, u)));
        gl.VertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, static_cast<GLsizei>(sizeof(BatchVert)),
                               reinterpret_cast<const void*>(offsetof(BatchVert, r)));
    }

    void bind_quad_attribs() {
        gl.BindBuffer(kGlArrayBuffer, quad_vbo);
        gl.EnableVertexAttribArray(0);
        gl.DisableVertexAttribArray(1);
        gl.DisableVertexAttribArray(2);
        gl.VertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, static_cast<GLsizei>(sizeof(float) * 2), nullptr);
    }

    void draw_unit_quad() {
        if (gl.has_vao() && quad_vao) {
            bind_vao(quad_vao);
        } else {
            bind_quad_attribs();
        }
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }

    void init_buffers() {
        // 1. Streaming ring VBO + static uint16 EBO for quad batching
        gl.GenBuffers(1, &batch_vbo);
        gl.GenBuffers(1, &batch_ebo);

        std::vector<uint16_t> indices(static_cast<size_t>(kMaxRingIndices));
        for (int q = 0; q < kMaxRingQuads; ++q) {
            const uint16_t base = static_cast<uint16_t>(q * 4);
            const size_t idx = static_cast<size_t>(q) * 6;
            indices[idx + 0] = static_cast<uint16_t>(base + 0);
            indices[idx + 1] = static_cast<uint16_t>(base + 1);
            indices[idx + 2] = static_cast<uint16_t>(base + 2);
            indices[idx + 3] = static_cast<uint16_t>(base + 0);
            indices[idx + 4] = static_cast<uint16_t>(base + 2);
            indices[idx + 5] = static_cast<uint16_t>(base + 3);
        }

        if (gl.has_vao()) {
            gl.GenVertexArrays(1, &batch_vao);
            gl.BindVertexArray(batch_vao);
        }
        gl.BindBuffer(kGlArrayBuffer, batch_vbo);
        gl.BufferData(kGlArrayBuffer, static_cast<ptrdiff_t>(kMaxRingVerts * sizeof(BatchVert)),
                      nullptr, kGlStreamDraw);
        gl.BindBuffer(kGlElementArrayBuffer, batch_ebo);
        gl.BufferData(kGlElementArrayBuffer, static_cast<ptrdiff_t>(indices.size() * sizeof(uint16_t)),
                      indices.data(), kGlStaticDraw);
        if (gl.has_vao()) {
            bind_batch_attribs();
        }

        // 2. Static 4-vertex unit-quad VBO for single-primitive shaders (GL_TRIANGLE_STRIP)
        static constexpr float kUnitQuad[8] = {
            0.0f, 0.0f,
            1.0f, 0.0f,
            0.0f, 1.0f,
            1.0f, 1.0f,
        };
        gl.GenBuffers(1, &quad_vbo);
        if (gl.has_vao()) {
            gl.GenVertexArrays(1, &quad_vao);
            gl.BindVertexArray(quad_vao);
        }
        gl.BindBuffer(kGlArrayBuffer, quad_vbo);
        gl.BufferData(kGlArrayBuffer, static_cast<ptrdiff_t>(sizeof(kUnitQuad)), kUnitQuad, kGlStaticDraw);
        if (gl.has_vao()) {
            gl.EnableVertexAttribArray(0);
            gl.VertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, static_cast<GLsizei>(sizeof(float) * 2), nullptr);
            gl.BindVertexArray(0);
        }
        gl.BindBuffer(kGlArrayBuffer, 0);
        gl.BindBuffer(kGlElementArrayBuffer, 0);

        batch_verts.reserve(1024);
    }

    bool init() {
        if (ready) return true;
        error.clear();

        if (!gl.load_all()) {
            error = "Missing required OpenGL 2.0+ shader/VBO entry points";
            gl.close();
            return false;
        }

        const char* sl_str = reinterpret_cast<const char*>(glGetString(kGlShadingLanguageVersion));
        const char* gl_str = reinterpret_cast<const char*>(glGetString(GL_VERSION));
        if (!sl_str || !gl_str) {
            error = "No active OpenGL context";
            gl.close();
            return false;
        }

        const int reported_sl = parse_version_hundreds(sl_str);
        int reported_gl = parse_version_hundreds(gl_str);
        GLint gl_maj = 0, gl_min = 0;
        glGetIntegerv(kGlMajorVersion, &gl_maj);
        glGetIntegerv(kGlMinorVersion, &gl_min);
        if (glGetError() == GL_NO_ERROR && gl_maj > 0) {
            reported_gl = gl_maj * 100 + gl_min * 10;
        }

        SavedGlState saved;
        saved.capture(gl);

        // Try best supported GLSL dialect (#version 330 core -> 130 -> 120)
        ShaderDialect order[3] = {ShaderDialect::None, ShaderDialect::None, ShaderDialect::None};
        int order_n = 0;
        if (reported_sl >= 330 || reported_sl == 0) order[order_n++] = ShaderDialect::Glsl330;
        if (reported_sl >= 130 || reported_sl == 0) order[order_n++] = ShaderDialect::Glsl130;
        if (reported_sl >= 120 || order_n == 0)     order[order_n++] = ShaderDialect::Glsl120;

        bool built = false;
        for (int i = 0; i < order_n; ++i) {
            if (build_core_programs(order[i])) {
                built = true;
                break;
            }
        }
        if (!built) {
            saved.restore(gl);
            gl.close();
            return false;
        }

        glsl_ver = (dialect == ShaderDialect::Glsl330) ? 330
                 : (dialect == ShaderDialect::Glsl130) ? 130 : 120;

        // Defer compiling optional GL 4.3 compute blur shader (and grad/comp/blur/yuv) until first use
        compute_supported = (gl.has_compute_procs() && dialect == ShaderDialect::Glsl330 &&
                             (reported_gl >= 430 || has_gl_extension(gl, "GL_ARB_compute_shader")));
        compute_ok = false;

        init_buffers();
        set_mat4_identity(xform_mat);
        recompute_mvp();

        saved.restore(gl);
        ready = true;
        return true;
    }

    void destroy_yuv_slot(YuvVideoSlot& s) {
        if (s.tex_y) { glDeleteTextures(1, &s.tex_y); s.tex_y = 0; }
        if (s.tex_u) { glDeleteTextures(1, &s.tex_u); s.tex_u = 0; }
        if (s.tex_v) { glDeleteTextures(1, &s.tex_v); s.tex_v = 0; }
        s.width = s.height = 0;
    }

    void shutdown() {
        if (!ready) {
            gl.close();
            return;
        }
        if (in_frame) {
            flush_batch();
            if (frame_restore_state) frame_saved.restore(gl);
            frame_restore_state = false;
            in_frame = false;
        }

        destroy_programs();

        if (gl.has_vao()) {
            if (batch_vao) { gl.DeleteVertexArrays(1, &batch_vao); batch_vao = 0; }
            if (quad_vao)  { gl.DeleteVertexArrays(1, &quad_vao);  quad_vao = 0; }
        }
        if (gl.DeleteBuffers) {
            if (batch_vbo) { gl.DeleteBuffers(1, &batch_vbo); batch_vbo = 0; }
            if (batch_ebo) { gl.DeleteBuffers(1, &batch_ebo); batch_ebo = 0; }
            if (quad_vbo)  { gl.DeleteBuffers(1, &quad_vbo);  quad_vbo = 0; }
        }
        if (gl.DeleteFramebuffers) {
            if (fbo_a) { gl.DeleteFramebuffers(1, &fbo_a); fbo_a = 0; }
            if (fbo_b) { gl.DeleteFramebuffers(1, &fbo_b); fbo_b = 0; }
        }
        if (blur_tex_a)  { glDeleteTextures(1, &blur_tex_a);  blur_tex_a = 0; }
        if (blur_tex_b)  { glDeleteTextures(1, &blur_tex_b);  blur_tex_b = 0; }
        if (capture_tex) { glDeleteTextures(1, &capture_tex); capture_tex = 0; }
        blur_alloc_w = blur_alloc_h = 0;
        capture_alloc_w = capture_alloc_h = 0;

        for (auto& kv : yuv_slots) destroy_yuv_slot(kv.second);
        yuv_slots.clear();
        yuv_pack_scratch.clear();
        batch_verts.clear();

        gl.close();
        ready = false;
        compute_supported = false;
        compute_ok = false;
        cached_qvs.clear();
        dialect = ShaderDialect::None;
        glsl_ver = 0;
    }

    // ------------------------------------------------------------------------
    // Streaming VBO Quad Batcher
    // ------------------------------------------------------------------------

    void set_batch_state(int mode, GLuint tex) {
        if (batch_mode != mode || (mode != 0 && batch_tex != tex)) {
            flush_batch();
            batch_mode = mode;
            batch_tex = tex;
        }
    }

    void push_batch_quad(float x0, float y0, float x1, float y1,
                         float u0, float v0, float u1, float v1,
                         uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
        if (static_cast<int>(batch_verts.size()) + 4 > kMaxRingVerts) {
            flush_batch();
        }
        batch_verts.push_back({x0, y0, u0, v0, r, g, b, a});
        batch_verts.push_back({x1, y0, u1, v0, r, g, b, a});
        batch_verts.push_back({x1, y1, u1, v1, r, g, b, a});
        batch_verts.push_back({x0, y1, u0, v1, r, g, b, a});
    }

    void flush_batch() {
        if (!ready || batch_verts.empty()) return;
        const int n_verts = static_cast<int>(batch_verts.size());
        const int n_quads = n_verts / 4;
        if (n_quads <= 0) {
            batch_verts.clear();
            return;
        }

        use_program(p_batch.prog);
        gl.UniformMatrix4fv(p_batch.mvp, 1, GL_FALSE, mvp_mat);
        gl.Uniform1i(p_batch.mode, batch_mode);
        if (batch_mode != 0) {
            bind_tex0(batch_tex);
            gl.Uniform1i(p_batch.tex, 0);
        }

        if (gl.has_vao() && batch_vao) {
            bind_vao(batch_vao);
            gl.BindBuffer(kGlArrayBuffer, batch_vbo);
        } else {
            bind_batch_attribs();
        }

        if (ring_quad_cursor + n_quads > kMaxRingQuads) {
            // Orphan streaming VBO to avoid implicit GPU pipeline stall
            gl.BufferData(kGlArrayBuffer, static_cast<ptrdiff_t>(kMaxRingVerts * sizeof(BatchVert)),
                          nullptr, kGlStreamDraw);
            ring_quad_cursor = 0;
        }

        const ptrdiff_t byte_off = static_cast<ptrdiff_t>(ring_quad_cursor * 4 * sizeof(BatchVert));
        const ptrdiff_t byte_sz  = static_cast<ptrdiff_t>(n_quads * 4 * sizeof(BatchVert));
        gl.BufferSubData(kGlArrayBuffer, byte_off, byte_sz, batch_verts.data());

        const uintptr_t idx_off = static_cast<uintptr_t>(ring_quad_cursor) * 6u * sizeof(uint16_t);
        glDrawElements(GL_TRIANGLES, n_quads * 6, GL_UNSIGNED_SHORT, reinterpret_cast<const void*>(idx_off));

        ring_quad_cursor += n_quads;
        batch_verts.clear();
    }

    void draw_solid_triangles_internal(const float* xy, size_t vert_count, Color c, uint8_t a) {
        if (!ready || !xy || vert_count < 3) return;
        flush_batch();

        use_program(p_batch.prog);
        gl.UniformMatrix4fv(p_batch.mvp, 1, GL_FALSE, mvp_mat);
        gl.Uniform1i(p_batch.mode, 0);

        if (gl.has_vao() && batch_vao) {
            bind_vao(batch_vao);
            gl.BindBuffer(kGlArrayBuffer, batch_vbo);
        } else {
            bind_batch_attribs();
        }

        size_t offset_v = 0;
        while (offset_v < vert_count) {
            const size_t chunk = std::min<size_t>(vert_count - offset_v, static_cast<size_t>(kMaxRingVerts) - 3u);
            const size_t chunk_tris = (chunk / 3u) * 3u;
            if (chunk_tris == 0) break;
            const int need_quads = static_cast<int>((chunk_tris + 3u) / 4u);
            if (ring_quad_cursor + need_quads > kMaxRingQuads) {
                gl.BufferData(kGlArrayBuffer, static_cast<ptrdiff_t>(kMaxRingVerts * sizeof(BatchVert)),
                              nullptr, kGlStreamDraw);
                ring_quad_cursor = 0;
            }
            batch_verts.resize(chunk_tris);
            for (size_t i = 0; i < chunk_tris; ++i) {
                batch_verts[i] = {xy[(offset_v + i) * 2 + 0], xy[(offset_v + i) * 2 + 1],
                                  0.0f, 0.0f, c.r, c.g, c.b, a};
            }
            const int first_vert = ring_quad_cursor * 4;
            const ptrdiff_t byte_off = static_cast<ptrdiff_t>(first_vert * sizeof(BatchVert));
            const ptrdiff_t byte_sz  = static_cast<ptrdiff_t>(chunk_tris * sizeof(BatchVert));
            gl.BufferSubData(kGlArrayBuffer, byte_off, byte_sz, batch_verts.data());
            glDrawArrays(GL_TRIANGLES, first_vert, static_cast<GLsizei>(chunk_tris));
            ring_quad_cursor += need_quads;
            batch_verts.clear();
            offset_v += chunk_tris;
        }
    }

    // ------------------------------------------------------------------------
    // Reusable Ping-Pong FBO / Capture Texture Management
    // ------------------------------------------------------------------------

    GLint rgba_internal_fmt() const {
        return (dialect == ShaderDialect::Glsl120) ? static_cast<GLint>(GL_RGBA) : static_cast<GLint>(kGlRgba8);
    }

    bool ensure_blur_targets(int w, int h, bool exact_size = false) {
        if (w <= 0 || h <= 0) return false;
        if (!compute_ok && !gl.has_fbo()) return false;

        if (blur_tex_a != 0 && blur_tex_b != 0) {
            if (exact_size) {
                if (blur_alloc_w == w && blur_alloc_h == h) return true;
            } else {
                if (blur_alloc_w >= w && blur_alloc_h >= h) return true;
            }
        }

        // Grow in 64px buckets when pooled, or exact size when caller expects [0..1] UVs
        const int alloc_w = exact_size ? w : std::max(blur_alloc_w, ((w + 63) & ~63));
        const int alloc_h = exact_size ? h : std::max(blur_alloc_h, ((h + 63) & ~63));

        auto alloc_tex = [&](GLuint& t) {
            if (!t) glGenTextures(1, &t);
            cur_tex0_valid = false;
            bind_tex0(t);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, static_cast<GLint>(kGlClampToEdge));
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, static_cast<GLint>(kGlClampToEdge));
            glTexImage2D(GL_TEXTURE_2D, 0, rgba_internal_fmt(), alloc_w, alloc_h, 0,
                         GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        };

        alloc_tex(blur_tex_a);
        alloc_tex(blur_tex_b);

        if (gl.has_fbo()) {
            if (!fbo_a) gl.GenFramebuffers(1, &fbo_a);
            if (!fbo_b) gl.GenFramebuffers(1, &fbo_b);

            GLint prev_fbo = 0;
            glGetIntegerv(kGlFramebufferBinding, &prev_fbo);

            gl.BindFramebuffer(kGlFramebuffer, fbo_a);
            gl.FramebufferTexture2D(kGlFramebuffer, kGlColorAttachment0, GL_TEXTURE_2D, blur_tex_a, 0);
            const bool ok_a = (gl.CheckFramebufferStatus(kGlFramebuffer) == kGlFramebufferComplete);

            gl.BindFramebuffer(kGlFramebuffer, fbo_b);
            gl.FramebufferTexture2D(kGlFramebuffer, kGlColorAttachment0, GL_TEXTURE_2D, blur_tex_b, 0);
            const bool ok_b = (gl.CheckFramebufferStatus(kGlFramebuffer) == kGlFramebufferComplete);

            gl.BindFramebuffer(kGlFramebuffer, static_cast<GLuint>(prev_fbo));

            if (!ok_a || !ok_b) {
                error = "Blur ping-pong FBO incomplete";
                return false;
            }
        }

        blur_alloc_w = alloc_w;
        blur_alloc_h = alloc_h;
        return true;
    }

    bool ensure_capture_tex(int w, int h) {
        if (w <= 0 || h <= 0) return false;
        if (capture_tex != 0 && capture_alloc_w >= w && capture_alloc_h >= h) return true;
        const int alloc_w = std::max(capture_alloc_w, ((w + 63) & ~63));
        const int alloc_h = std::max(capture_alloc_h, ((h + 63) & ~63));
        if (!capture_tex) glGenTextures(1, &capture_tex);
        cur_tex0_valid = false;
        bind_tex0(capture_tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, static_cast<GLint>(kGlClampToEdge));
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, static_cast<GLint>(kGlClampToEdge));
        glTexImage2D(GL_TEXTURE_2D, 0, rgba_internal_fmt(), alloc_w, alloc_h, 0,
                     GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        capture_alloc_w = alloc_w;
        capture_alloc_h = alloc_h;
        return true;
    }

    // Runs separable Gaussian blur on subrect [0..src_sub_w, 0..src_sub_h] of src_tex (total size src_tex_w x src_tex_h)
    // and writes blurred result into [0..dst_w, 0..dst_h] of blur_tex_a. Returns blur_tex_a or 0.
    GLuint run_separable_blur(GLuint src_tex, int src_tex_w, int src_tex_h,
                              int src_sub_w, int src_sub_h,
                              float sigma_px, bool half_res,
                              bool exact_target_size,
                              int& out_dst_w, int& out_dst_h) {
        if (!src_tex || src_sub_w <= 0 || src_sub_h <= 0 || src_tex_w <= 0 || src_tex_h <= 0) return 0;
        if (!ensure_blur_programs()) return 0;

        const bool use_half = half_res && src_sub_w >= 8 && src_sub_h >= 8 && sigma_px >= 1.5f;
        const int dst_w = use_half ? std::max(1, (src_sub_w + 1) / 2) : src_sub_w;
        const int dst_h = use_half ? std::max(1, (src_sub_h + 1) / 2) : src_sub_h;
        if (!ensure_blur_targets(dst_w, dst_h, exact_target_size)) return 0;

        out_dst_w = dst_w;
        out_dst_h = dst_h;

        const float sigma_buf = use_half ? (sigma_px * 0.5f) : sigma_px;
        int passes = 1;
        if (sigma_buf > 4.2f) {
            const float want = std::min(sigma_buf / 4.0f, 2.0f);
            passes = static_cast<int>(std::ceil(want * want));
        }
        const float sigma_pass = std::min(sigma_buf / std::sqrt(static_cast<float>(passes)), 4.5f);

        int tap_count = 1;
        float offsets[kMaxBlurTaps]{};
        float weights[kMaxBlurTaps]{};
        compute_gaussian_taps(sigma_pass, tap_count, offsets, weights);

        const float src_u_max = static_cast<float>(src_sub_w) / static_cast<float>(src_tex_w);
        const float src_v_max = static_cast<float>(src_sub_h) / static_cast<float>(src_tex_h);
        const float dst_u_max = static_cast<float>(dst_w) / static_cast<float>(blur_alloc_w);
        const float dst_v_max = static_cast<float>(dst_h) / static_cast<float>(blur_alloc_h);

        if (compute_ok && p_blur_c.prog) {
            use_program(p_blur_c.prog);
            gl.Uniform1i(p_blur_c.tex, 0);
            gl.Uniform1i(p_blur_c.tap_count, tap_count);
            gl.Uniform1fv(p_blur_c.offsets, kMaxBlurTaps, offsets);
            gl.Uniform1fv(p_blur_c.weights, kMaxBlurTaps, weights);
            gl.Uniform2f(p_blur_c.dst_size, static_cast<float>(dst_w), static_cast<float>(dst_h));

            const GLuint gx = static_cast<GLuint>((dst_w + 15) / 16);
            const GLuint gy = static_cast<GLuint>((dst_h + 15) / 16);

            for (int p = 0; p < passes; ++p) {
                // Horizontal pass: (p==0 ? src_tex : blur_tex_a) -> blur_tex_b
                const GLuint h_src = (p == 0) ? src_tex : blur_tex_a;
                const float h_tw = static_cast<float>((p == 0) ? src_tex_w : blur_alloc_w);
                const float h_th = static_cast<float>((p == 0) ? src_tex_h : blur_alloc_h);
                const float h_umax = (p == 0) ? src_u_max : dst_u_max;
                const float h_vmax = (p == 0) ? src_v_max : dst_v_max;
                const float h_inv_x = (p == 0) ? (src_u_max / static_cast<float>(dst_w))
                                               : (1.0f / static_cast<float>(blur_alloc_w));
                const float h_inv_y = (p == 0) ? (src_v_max / static_cast<float>(dst_h))
                                               : (1.0f / static_cast<float>(blur_alloc_h));

                bind_tex0(h_src);
                gl.BindImageTexture(0, blur_tex_b, 0, GL_FALSE, 0, kGlWriteOnly, kGlRgba8);
                gl.Uniform2f(p_blur_c.inv_tex, h_inv_x, h_inv_y);
                gl.Uniform2f(p_blur_c.step, (p == 0 && use_half) ? (2.0f / h_tw) : (1.0f / h_tw), 0.0f);
                gl.Uniform4f(p_blur_c.uv_bounds, 0.5f / h_tw, 0.5f / h_th,
                             std::max(0.5f / h_tw, h_umax - 0.5f / h_tw),
                             std::max(0.5f / h_th, h_vmax - 0.5f / h_th));
                gl.DispatchCompute(gx, gy, 1u);
                gl.MemoryBarrier(kGlShaderImageAccessBarrier | kGlTextureFetchBarrierBit);

                // Vertical pass: blur_tex_b -> blur_tex_a
                const float v_tw = static_cast<float>(blur_alloc_w);
                const float v_th = static_cast<float>(blur_alloc_h);
                bind_tex0(blur_tex_b);
                gl.BindImageTexture(0, blur_tex_a, 0, GL_FALSE, 0, kGlWriteOnly, kGlRgba8);
                gl.Uniform2f(p_blur_c.inv_tex, 1.0f / v_tw, 1.0f / v_th);
                gl.Uniform2f(p_blur_c.step, 0.0f, 1.0f / v_th);
                gl.Uniform4f(p_blur_c.uv_bounds, 0.5f / v_tw, 0.5f / v_th,
                             std::max(0.5f / v_tw, dst_u_max - 0.5f / v_tw),
                             std::max(0.5f / v_th, dst_v_max - 0.5f / v_th));
                gl.DispatchCompute(gx, gy, 1u);
                gl.MemoryBarrier(kGlShaderImageAccessBarrier | kGlTextureFetchBarrierBit);
            }
            return blur_tex_a;
        }

        // Fragment FBO Ping-Pong Path (OpenGL 3.3 / 2.1)
        GLint prev_fbo = 0;
        GLint prev_vp[4]{};
        GLboolean prev_scissor = glIsEnabled(GL_SCISSOR_TEST);
        GLboolean prev_blend = glIsEnabled(GL_BLEND);
        glGetIntegerv(kGlFramebufferBinding, &prev_fbo);
        glGetIntegerv(GL_VIEWPORT, prev_vp);

        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_BLEND);

        // NDC fullscreen ortho mapping [0..1]x[0..1] -> [-1..1]x[-1..1] (bottom-left FBO origin)
        float ndc_mat[16]{};
        ndc_mat[0]  =  2.0f;
        ndc_mat[5]  =  2.0f;
        ndc_mat[10] =  1.0f;
        ndc_mat[12] = -1.0f;
        ndc_mat[13] = -1.0f;
        ndc_mat[15] =  1.0f;

        use_program(p_blur_f.prog);
        gl.UniformMatrix4fv(p_blur_f.mvp, 1, GL_FALSE, ndc_mat);
        gl.Uniform4f(p_blur_f.quad_rect, 0.0f, 0.0f, 1.0f, 1.0f);
        gl.Uniform2f(p_blur_f.box_origin, 0.0f, 0.0f);
        gl.Uniform2f(p_blur_f.box_center, 0.5f, 0.5f);
        gl.Uniform1i(p_blur_f.tex, 0);
        gl.Uniform1i(p_blur_f.tap_count, tap_count);
        gl.Uniform1fv(p_blur_f.offsets, kMaxBlurTaps, offsets);
        gl.Uniform1fv(p_blur_f.weights, kMaxBlurTaps, weights);

        glViewport(0, 0, dst_w, dst_h);

        for (int p = 0; p < passes; ++p) {
            // Horizontal pass -> fbo_b (blur_tex_b)
            const GLuint h_src = (p == 0) ? src_tex : blur_tex_a;
            const float h_tw = static_cast<float>((p == 0) ? src_tex_w : blur_alloc_w);
            const float h_th = static_cast<float>((p == 0) ? src_tex_h : blur_alloc_h);
            const float h_umax = (p == 0) ? src_u_max : dst_u_max;
            const float h_vmax = (p == 0) ? src_v_max : dst_v_max;

            gl.BindFramebuffer(kGlFramebuffer, fbo_b);
            bind_tex0(h_src);
            gl.Uniform4f(p_blur_f.uv_rect, 0.0f, 0.0f, h_umax, h_vmax);
            gl.Uniform2f(p_blur_f.step, (p == 0 && use_half) ? (2.0f / h_tw) : (1.0f / h_tw), 0.0f);
            gl.Uniform4f(p_blur_f.uv_bounds, 0.5f / h_tw, 0.5f / h_th,
                         std::max(0.5f / h_tw, h_umax - 0.5f / h_tw),
                         std::max(0.5f / h_th, h_vmax - 0.5f / h_th));
            draw_unit_quad();

            // Vertical pass -> fbo_a (blur_tex_a)
            const float v_tw = static_cast<float>(blur_alloc_w);
            const float v_th = static_cast<float>(blur_alloc_h);
            gl.BindFramebuffer(kGlFramebuffer, fbo_a);
            bind_tex0(blur_tex_b);
            gl.Uniform4f(p_blur_f.uv_rect, 0.0f, 0.0f, dst_u_max, dst_v_max);
            gl.Uniform2f(p_blur_f.step, 0.0f, 1.0f / v_th);
            gl.Uniform4f(p_blur_f.uv_bounds, 0.5f / v_tw, 0.5f / v_th,
                         std::max(0.5f / v_tw, dst_u_max - 0.5f / v_tw),
                         std::max(0.5f / v_th, dst_v_max - 0.5f / v_th));
            draw_unit_quad();
        }

        gl.BindFramebuffer(kGlFramebuffer, static_cast<GLuint>(prev_fbo));
        glViewport(prev_vp[0], prev_vp[1], prev_vp[2], prev_vp[3]);
        if (prev_scissor) glEnable(GL_SCISSOR_TEST);
        if (prev_blend) glEnable(GL_BLEND);
        cur_scissor_valid = false;

        return blur_tex_a;
    }

    // ------------------------------------------------------------------------
    // Draw Helpers
    // ------------------------------------------------------------------------

    bool draw_tex_composite_internal(const GpuTextureQuadParams& params) {
        if (!params.tex_id || params.dst_rect.empty() || params.opacity <= 0.0f) return false;
        if (!ensure_comp_program()) return false;
        flush_batch();

        float mvp[16];
        if (params.has_transform) {
            mul_mat4(mvp, proj_ortho, params.transform);
        } else {
            std::memcpy(mvp, mvp_mat, sizeof(mvp));
        }

        const CornerRadii cr = clamp_css_radii(params.radii, params.dst_rect.w, params.dst_rect.h);
        const bool has_r = cr.any();
        const bool has_flt = !params.filter.is_identity();

        float cmat[16];
        float cbias[4];
        if (has_flt) {
            params.filter.build_color_matrix(cmat, cbias);
        } else {
            set_mat4_identity(cmat);
            cbias[0] = cbias[1] = cbias[2] = cbias[3] = 0.0f;
        }

        const float v0 = params.flip_y ? params.v1 : params.v0;
        const float v1 = params.flip_y ? params.v0 : params.v1;

        use_program(p_comp.prog);
        gl.UniformMatrix4fv(p_comp.mvp, 1, GL_FALSE, mvp);
        gl.Uniform4f(p_comp.quad_rect, params.dst_rect.x, params.dst_rect.y,
                     params.dst_rect.w, params.dst_rect.h);
        gl.Uniform4f(p_comp.uv_rect, params.u0, v0, params.u1, v1);
        gl.Uniform2f(p_comp.box_origin, params.dst_rect.x, params.dst_rect.y);
        gl.Uniform2f(p_comp.box_center,
                     params.dst_rect.x + params.dst_rect.w * 0.5f,
                     params.dst_rect.y + params.dst_rect.h * 0.5f);
        bind_tex0(static_cast<GLuint>(params.tex_id));
        gl.Uniform1i(p_comp.tex, 0);
        gl.UniformMatrix4fv(p_comp.color_mat, 1, GL_FALSE, cmat);
        gl.Uniform4f(p_comp.color_bias, cbias[0], cbias[1], cbias[2], cbias[3]);
        gl.Uniform1i(p_comp.use_filter, has_flt ? 1 : 0);
        gl.Uniform1i(p_comp.premultiplied, params.premultiplied ? 1 : 0);
        gl.Uniform2f(p_comp.half_size, params.dst_rect.w * 0.5f, params.dst_rect.h * 0.5f);
        gl.Uniform4f(p_comp.radii, cr.tl, cr.tr, cr.br, cr.bl);
        gl.Uniform1i(p_comp.has_radii, has_r ? 1 : 0);
        gl.Uniform1f(p_comp.opacity, std::clamp(params.opacity, 0.0f, 1.0f));

        draw_unit_quad();
        return true;
    }

    // Uploads a 1-channel or 2-channel plane with arbitrary stride
    void upload_plane_tex(GLuint& tex, int w, int h, int stride, int bpp,
                          const uint8_t* data, bool realloc_tex,
                          GLint internal_fmt, GLenum fmt) {
        if (!tex) {
            glGenTextures(1, &tex);
            realloc_tex = true;
        }
        cur_tex0_valid = false;
        bind_tex0(tex);
        if (realloc_tex) {
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, static_cast<GLint>(kGlClampToEdge));
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, static_cast<GLint>(kGlClampToEdge));
        }

        const int tight_row = w * bpp;
        const int eff_stride = (stride >= tight_row) ? stride : tight_row;
        const uint8_t* upload_ptr = data;
        GLint unpack_row_len = 0;

        if (eff_stride != tight_row) {
            if ((eff_stride % bpp) == 0) {
                unpack_row_len = static_cast<GLint>(eff_stride / bpp);
            } else {
                yuv_pack_scratch.resize(static_cast<size_t>(tight_row) * static_cast<size_t>(h));
                for (int y = 0; y < h; ++y) {
                    std::memcpy(yuv_pack_scratch.data() + static_cast<size_t>(y) * static_cast<size_t>(tight_row),
                                data + static_cast<size_t>(y) * static_cast<size_t>(eff_stride),
                                static_cast<size_t>(tight_row));
                }
                upload_ptr = yuv_pack_scratch.data();
            }
        }

        GLint prev_align = 4;
        GLint prev_row_len = 0;
        glGetIntegerv(GL_UNPACK_ALIGNMENT, &prev_align);
        glGetIntegerv(GL_UNPACK_ROW_LENGTH, &prev_row_len);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, unpack_row_len);

        if (realloc_tex) {
            glTexImage2D(GL_TEXTURE_2D, 0, internal_fmt, w, h, 0, fmt, GL_UNSIGNED_BYTE, upload_ptr);
        } else {
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, fmt, GL_UNSIGNED_BYTE, upload_ptr);
        }

        glPixelStorei(GL_UNPACK_ROW_LENGTH, prev_row_len);
        glPixelStorei(GL_UNPACK_ALIGNMENT, prev_align);
    }
};

#else // !BRWSR_HAS_GL && !BRWSR_KRNL

struct GlGpuAccel::Impl {
    std::string error = "Built without OpenGL support";
};

#endif // BRWSR_HAS_GL || BRWSR_KRNL

// ============================================================================
// GlGpuAccel Public Methods
// ============================================================================

GlGpuAccel::GlGpuAccel() : _impl(std::make_unique<Impl>()) {}
GlGpuAccel::~GlGpuAccel() { shutdown(); }

bool GlGpuAccel::init() {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    return _impl->init();
#else
    return false;
#endif
}

void GlGpuAccel::shutdown() {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    _impl->shutdown();
#endif
}

bool GlGpuAccel::available() const {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    return _impl->ready;
#else
    return false;
#endif
}

bool GlGpuAccel::has_compute() const {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    return _impl->ready && (_impl->compute_ok || (_impl->compute_supported && !_impl->blur_c_attempted));
#else
    return false;
#endif
}

int GlGpuAccel::glsl_version() const {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    return _impl->ready ? _impl->glsl_ver : 0;
#else
    return 0;
#endif
}

bool GlGpuAccel::has_mipmaps() const {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    return _impl->ready && _impl->gl.GenerateMipmap != nullptr;
#else
    return false;
#endif
}

void GlGpuAccel::generate_mipmap() {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (has_mipmaps()) _impl->gl.GenerateMipmap(GL_TEXTURE_2D);
#endif
}

const char* GlGpuAccel::last_error() const {
    return _impl->error.c_str();
}

void GlGpuAccel::begin_frame(int viewport_w, int viewport_h, bool save_restore_state) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (!_impl->ready || viewport_w <= 0 || viewport_h <= 0) return;
    if (_impl->in_frame) {
        _impl->flush_batch();
    } else {
        _impl->frame_restore_state = save_restore_state;
        if (save_restore_state) {
            _impl->frame_saved.capture(_impl->gl);
        }
        _impl->in_frame = true;
    }
    _impl->invalidate_state_cache();
    _impl->vp_w = viewport_w;
    _impl->vp_h = viewport_h;
    _impl->has_xform = false;
    set_mat4_identity(_impl->xform_mat);
    _impl->recompute_mvp();

    glViewport(0, 0, viewport_w, viewport_h);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glEnable(GL_BLEND);
    if (_impl->gl.BlendFuncSeparate) {
        _impl->gl.BlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC_ALPHA,
                                    GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    } else {
        glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    }
#else
    (void)viewport_w; (void)viewport_h; (void)save_restore_state;
#endif
}

void GlGpuAccel::set_transform_2d(const float m[6]) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (!_impl->ready || !m) return;
    float* xm = _impl->xform_mat;
    if (_impl->has_xform &&
        xm[0] == m[0] && xm[1] == m[1] &&
        xm[4] == m[2] && xm[5] == m[3] &&
        xm[12] == m[4] && xm[13] == m[5]) {
        return;
    }
    _impl->flush_batch();
    _impl->has_xform = true;
    xm[0] = m[0]; xm[1] = m[1]; xm[2]  = 0.0f; xm[3]  = 0.0f;
    xm[4] = m[2]; xm[5] = m[3]; xm[6]  = 0.0f; xm[7]  = 0.0f;
    xm[8] = 0.0f; xm[9] = 0.0f; xm[10] = 1.0f; xm[11] = 0.0f;
    xm[12] = m[4]; xm[13] = m[5]; xm[14] = 0.0f; xm[15] = 1.0f;
    _impl->recompute_mvp();
#else
    (void)m;
#endif
}

void GlGpuAccel::clear_transform() {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (!_impl->ready || !_impl->has_xform) return;
    _impl->flush_batch();
    _impl->has_xform = false;
    set_mat4_identity(_impl->xform_mat);
    _impl->recompute_mvp();
#endif
}

void GlGpuAccel::set_scissor(const Rect& clip_rect) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (!_impl->ready) return;
    const int vw = _impl->vp_w;
    const int vh = _impl->vp_h;
    if (clip_rect.x <= 0.0f && clip_rect.y <= 0.0f &&
        clip_rect.x + clip_rect.w >= static_cast<float>(vw) &&
        clip_rect.y + clip_rect.h >= static_cast<float>(vh)) {
        if (_impl->cur_scissor_valid && !_impl->cur_scissor_en) return;
        _impl->flush_batch();
        glDisable(GL_SCISSOR_TEST);
        _impl->cur_scissor_valid = true;
        _impl->cur_scissor_en = false;
        return;
    }
    const int sx0 = std::clamp(static_cast<int>(std::floor(clip_rect.x)), 0, vw);
    const int sy0 = std::clamp(static_cast<int>(std::floor(clip_rect.y)), 0, vh);
    const int sx1 = std::clamp(static_cast<int>(std::ceil(clip_rect.x + clip_rect.w)), 0, vw);
    const int sy1 = std::clamp(static_cast<int>(std::ceil(clip_rect.y + clip_rect.h)), 0, vh);
    const int sc_x = sx0;
    const int sc_y = std::max(0, vh - sy1);
    const int sc_w = std::max(0, sx1 - sx0);
    const int sc_h = std::max(0, sy1 - sy0);
    if (_impl->cur_scissor_valid && _impl->cur_scissor_en &&
        _impl->cur_sc_x == sc_x && _impl->cur_sc_y == sc_y &&
        _impl->cur_sc_w == sc_w && _impl->cur_sc_h == sc_h) {
        return;
    }
    _impl->flush_batch();
    if (!_impl->cur_scissor_valid || !_impl->cur_scissor_en) {
        glEnable(GL_SCISSOR_TEST);
    }
    glScissor(sc_x, sc_y, sc_w, sc_h);
    _impl->cur_scissor_valid = true;
    _impl->cur_scissor_en = true;
    _impl->cur_sc_x = sc_x;
    _impl->cur_sc_y = sc_y;
    _impl->cur_sc_w = sc_w;
    _impl->cur_sc_h = sc_h;
#else
    (void)clip_rect;
#endif
}

void GlGpuAccel::clear_scissor() {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (!_impl->ready) return;
    if (_impl->cur_scissor_valid && !_impl->cur_scissor_en) return;
    _impl->flush_batch();
    glDisable(GL_SCISSOR_TEST);
    _impl->cur_scissor_valid = true;
    _impl->cur_scissor_en = false;
#endif
}

void GlGpuAccel::invalidate_tex0() {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_impl->ready) _impl->cur_tex0_valid = false;
#endif
}

void GlGpuAccel::flush() {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (!_impl->ready) return;
    _impl->flush_batch();
#endif
}

void GlGpuAccel::end_frame() {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (!_impl->ready || !_impl->in_frame) return;
    _impl->flush_batch();
    _impl->has_xform = false;
    set_mat4_identity(_impl->xform_mat);
    if (_impl->frame_restore_state) {
        _impl->frame_saved.restore(_impl->gl);
    } else {
        const auto& gl = _impl->gl;
        gl.UseProgram(0);
        if (gl.has_vao()) {
            gl.BindVertexArray(0);
        } else {
            gl.DisableVertexAttribArray(0);
            gl.DisableVertexAttribArray(1);
            gl.DisableVertexAttribArray(2);
        }
        gl.BindBuffer(kGlArrayBuffer, 0);
        gl.BindBuffer(kGlElementArrayBuffer, 0);
        glDisable(GL_SCISSOR_TEST);
    }
    _impl->frame_restore_state = false;
    _impl->invalidate_state_cache();
    _impl->in_frame = false;
#endif
}

// ----------------------------------------------------------------------------
// 2. Streaming VBO Quad/Batch Renderer
// ----------------------------------------------------------------------------

void GlGpuAccel::draw_solid_quad(Rect r, Color c, float opacity) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (!_impl->ready || r.empty() || c.transparent() || opacity <= 0.0f) return;
    const uint8_t a = clamp_u8(static_cast<float>(c.a) * std::clamp(opacity, 0.0f, 1.0f));
    if (a == 0) return;
    Impl::AutoScope scope(_impl.get());
    _impl->set_batch_state(0, 0);
    _impl->push_batch_quad(r.x, r.y, r.x + r.w, r.y + r.h, 0.0f, 0.0f, 0.0f, 0.0f, c.r, c.g, c.b, a);
#else
    (void)r; (void)c; (void)opacity;
#endif
}

void GlGpuAccel::draw_solid_triangles(const float* xy, size_t vert_count, Color c, float opacity) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (!_impl->ready || !xy || vert_count < 3 || c.transparent() || opacity <= 0.0f) return;
    const uint8_t a = clamp_u8(static_cast<float>(c.a) * std::clamp(opacity, 0.0f, 1.0f));
    if (a == 0) return;
    Impl::AutoScope scope(_impl.get());
    _impl->draw_solid_triangles_internal(xy, vert_count, c, a);
#else
    (void)xy; (void)vert_count; (void)c; (void)opacity;
#endif
}

void GlGpuAccel::draw_textured_quad(uint32_t tex_id, Rect r,
                                    float u0, float v0, float u1, float v1,
                                    Color tint, float opacity) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (!_impl->ready || !tex_id || r.empty() || opacity <= 0.0f) return;
    const uint8_t a = clamp_u8(static_cast<float>(tint.a) * std::clamp(opacity, 0.0f, 1.0f));
    if (a == 0) return;
    Impl::AutoScope scope(_impl.get());
    _impl->set_batch_state(1, static_cast<GLuint>(tex_id));
    _impl->push_batch_quad(r.x, r.y, r.x + r.w, r.y + r.h, u0, v0, u1, v1, tint.r, tint.g, tint.b, a);
#else
    (void)tex_id; (void)r; (void)u0; (void)v0; (void)u1; (void)v1; (void)tint; (void)opacity;
#endif
}

// ----------------------------------------------------------------------------
// 3. GPU SDF 2D Primitives
// ----------------------------------------------------------------------------

bool GlGpuAccel::draw_sdf_rect(Rect r, Color fill, CornerRadii radii, float opacity) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (!_impl->ready || r.empty() || fill.transparent() || opacity <= 0.0f) return false;
    Impl::AutoScope scope(_impl.get());
    _impl->flush_batch();

    const CornerRadii cr = clamp_css_radii(radii, r.w, r.h);
    const float pad = 1.0f;
    const auto& p = _impl->p_sdf;
    const auto& gl = _impl->gl;

    _impl->use_program(p.prog);
    gl.UniformMatrix4fv(p.mvp, 1, GL_FALSE, _impl->mvp_mat);
    gl.Uniform4f(p.quad_rect, r.x - pad, r.y - pad, r.w + pad * 2.0f, r.h + pad * 2.0f);
    gl.Uniform4f(p.uv_rect, 0.0f, 0.0f, 1.0f, 1.0f);
    gl.Uniform2f(p.box_origin, r.x, r.y);
    gl.Uniform2f(p.box_center, r.x + r.w * 0.5f, r.y + r.h * 0.5f);
    gl.Uniform1i(p.kind, 0);
    gl.Uniform2f(p.half_size, r.w * 0.5f, r.h * 0.5f);
    gl.Uniform4f(p.radii, cr.tl, cr.tr, cr.br, cr.bl);
    gl.Uniform4f(p.color_t, fill.r / 255.0f, fill.g / 255.0f, fill.b / 255.0f, fill.a / 255.0f);
    gl.Uniform1f(p.opacity, std::clamp(opacity, 0.0f, 1.0f));
    _impl->draw_unit_quad();
    return true;
#else
    (void)r; (void)fill; (void)radii; (void)opacity;
    return false;
#endif
}

bool GlGpuAccel::draw_sdf_rect(Rect r, Color fill, float uniform_radius, float opacity) {
    return draw_sdf_rect(r, fill, CornerRadii::uniform(uniform_radius), opacity);
}

bool GlGpuAccel::draw_sdf_border(Rect r, float bt, float br, float bb, float bl,
                                 Color ct, Color cr, Color cb, Color cl,
                                 CornerRadii radii, float opacity) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (!_impl->ready || r.empty() || opacity <= 0.0f) return false;
    bt = std::max(0.0f, bt);
    br = std::max(0.0f, br);
    bb = std::max(0.0f, bb);
    bl = std::max(0.0f, bl);
    if (bt <= 0.0f && br <= 0.0f && bb <= 0.0f && bl <= 0.0f) return false;
    if ((bt <= 0.0f || ct.transparent()) && (br <= 0.0f || cr.transparent()) &&
        (bb <= 0.0f || cb.transparent()) && (bl <= 0.0f || cl.transparent())) return false;

    Impl::AutoScope scope(_impl.get());
    _impl->flush_batch();

    const CornerRadii outer_r = clamp_css_radii(radii, r.w, r.h);
    const float inner_w = std::max(0.0f, r.w - bl - br);
    const float inner_h = std::max(0.0f, r.h - bt - bb);
    const CornerRadii inner_r = clamp_css_radii({
        std::max(0.0f, outer_r.tl - std::max(bt, bl)),
        std::max(0.0f, outer_r.tr - std::max(bt, br)),
        std::max(0.0f, outer_r.br - std::max(bb, br)),
        std::max(0.0f, outer_r.bl - std::max(bb, bl)),
    }, inner_w, inner_h);

    const float pad = 1.0f;
    const auto& p = _impl->p_sdf;
    const auto& gl = _impl->gl;

    _impl->use_program(p.prog);
    gl.UniformMatrix4fv(p.mvp, 1, GL_FALSE, _impl->mvp_mat);
    gl.Uniform4f(p.quad_rect, r.x - pad, r.y - pad, r.w + pad * 2.0f, r.h + pad * 2.0f);
    gl.Uniform4f(p.uv_rect, 0.0f, 0.0f, 1.0f, 1.0f);
    gl.Uniform2f(p.box_origin, r.x, r.y);
    gl.Uniform2f(p.box_center, r.x + r.w * 0.5f, r.y + r.h * 0.5f);
    gl.Uniform1i(p.kind, 1);
    gl.Uniform2f(p.half_size, r.w * 0.5f, r.h * 0.5f);
    gl.Uniform4f(p.radii, outer_r.tl, outer_r.tr, outer_r.br, outer_r.bl);
    gl.Uniform4f(p.color_t, ct.r / 255.0f, ct.g / 255.0f, ct.b / 255.0f, ct.a / 255.0f);
    gl.Uniform4f(p.color_r, cr.r / 255.0f, cr.g / 255.0f, cr.b / 255.0f, cr.a / 255.0f);
    gl.Uniform4f(p.color_b, cb.r / 255.0f, cb.g / 255.0f, cb.b / 255.0f, cb.a / 255.0f);
    gl.Uniform4f(p.color_l, cl.r / 255.0f, cl.g / 255.0f, cl.b / 255.0f, cl.a / 255.0f);
    gl.Uniform4f(p.border_w, bt, br, bb, bl);
    gl.Uniform2f(p.inner_off, (bl - br) * 0.5f, (bt - bb) * 0.5f);
    gl.Uniform2f(p.inner_half, inner_w * 0.5f, inner_h * 0.5f);
    gl.Uniform4f(p.inner_radii, inner_r.tl, inner_r.tr, inner_r.br, inner_r.bl);
    gl.Uniform1f(p.opacity, std::clamp(opacity, 0.0f, 1.0f));
    _impl->draw_unit_quad();
    return true;
#else
    (void)r; (void)bt; (void)br; (void)bb; (void)bl;
    (void)ct; (void)cr; (void)cb; (void)cl; (void)radii; (void)opacity;
    return false;
#endif
}

bool GlGpuAccel::draw_sdf_border(Rect r, float width, Color color, CornerRadii radii, float opacity) {
    return draw_sdf_border(r, width, width, width, width, color, color, color, color, radii, opacity);
}

bool GlGpuAccel::draw_sdf_shadow(Rect box, Color color, float blur_radius, float spread,
                                 CornerRadii radii, bool inset, float opacity,
                                 float offset_x, float offset_y) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (!_impl->ready || box.empty() || color.transparent() || opacity <= 0.0f) return false;
    Impl::AutoScope scope(_impl.get());
    _impl->flush_batch();

    const float blur = std::max(0.0f, blur_radius);
    const float sigma = blur * 0.5f;
    const CornerRadii box_r = clamp_css_radii(radii, box.w, box.h);

    auto adjust_radius = [](float r, float delta) -> float {
        if (r <= 0.0f && delta > 0.0f) return 0.0f;
        return std::max(0.0f, r + delta);
    };

    float sh_w = 0.0f, sh_h = 0.0f;
    CornerRadii sh_r{};
    Rect quad{};

    if (!inset) {
        sh_w = std::max(0.0f, box.w + spread * 2.0f);
        sh_h = std::max(0.0f, box.h + spread * 2.0f);
        sh_r = clamp_css_radii({
            adjust_radius(box_r.tl, spread),
            adjust_radius(box_r.tr, spread),
            adjust_radius(box_r.br, spread),
            adjust_radius(box_r.bl, spread),
        }, sh_w, sh_h);
        const float margin = std::ceil(sigma * 3.0f) + 1.0f;
        const float grow = std::max(0.0f, spread) + margin;
        quad = {box.x - grow, box.y - grow, box.w + grow * 2.0f, box.h + grow * 2.0f};
    } else {
        sh_w = std::max(0.0f, box.w - spread * 2.0f);
        sh_h = std::max(0.0f, box.h - spread * 2.0f);
        sh_r = clamp_css_radii({
            adjust_radius(box_r.tl, -spread),
            adjust_radius(box_r.tr, -spread),
            adjust_radius(box_r.br, -spread),
            adjust_radius(box_r.bl, -spread),
        }, sh_w, sh_h);
        const float pad = 1.0f;
        quad = {box.x - pad, box.y - pad, box.w + pad * 2.0f, box.h + pad * 2.0f};
    }

    const auto& p = _impl->p_sdf;
    const auto& gl = _impl->gl;

    _impl->use_program(p.prog);
    gl.UniformMatrix4fv(p.mvp, 1, GL_FALSE, _impl->mvp_mat);
    gl.Uniform4f(p.quad_rect, quad.x, quad.y, quad.w, quad.h);
    gl.Uniform4f(p.uv_rect, 0.0f, 0.0f, 1.0f, 1.0f);
    gl.Uniform2f(p.box_origin, box.x, box.y);
    gl.Uniform2f(p.box_center, box.x + box.w * 0.5f, box.y + box.h * 0.5f);
    gl.Uniform1i(p.kind, 2);
    gl.Uniform2f(p.half_size, box.w * 0.5f, box.h * 0.5f);
    gl.Uniform4f(p.radii, box_r.tl, box_r.tr, box_r.br, box_r.bl);
    gl.Uniform4f(p.color_t, color.r / 255.0f, color.g / 255.0f, color.b / 255.0f, color.a / 255.0f);
    gl.Uniform2f(p.inner_off, offset_x, offset_y);
    gl.Uniform2f(p.inner_half, sh_w * 0.5f, sh_h * 0.5f);
    gl.Uniform4f(p.inner_radii, sh_r.tl, sh_r.tr, sh_r.br, sh_r.bl);
    gl.Uniform1f(p.sigma, sigma);
    gl.Uniform1i(p.inset, inset ? 1 : 0);
    gl.Uniform1f(p.opacity, std::clamp(opacity, 0.0f, 1.0f));
    _impl->draw_unit_quad();
    return true;
#else
    (void)box; (void)color; (void)blur_radius; (void)spread; (void)radii; (void)inset; (void)opacity;
    (void)offset_x; (void)offset_y;
    return false;
#endif
}

// ----------------------------------------------------------------------------
// 4. GPU Analytical Gradients
// ----------------------------------------------------------------------------

bool GlGpuAccel::draw_gradient(Rect r, const GpuGradientParams& params) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (!_impl->ready || r.empty() || params.stop_count <= 0 || params.opacity <= 0.0f) return false;
    Impl::AutoScope scope(_impl.get());
    if (!_impl->ensure_grad_program()) return false;
    _impl->flush_batch();

    const int n = std::clamp(params.stop_count, 1, kMaxGpuGradientStops);
    float colors[kMaxGpuGradientStops * 4]{};
    float pos[kMaxGpuGradientStops]{};
    for (int i = 0; i < n; ++i) {
        const Color& c = params.stops[i].color; // interpolated premultiplied
        const float a = c.a / 255.0f;
        colors[i * 4 + 0] = c.r / 255.0f * a;
        colors[i * 4 + 1] = c.g / 255.0f * a;
        colors[i * 4 + 2] = c.b / 255.0f * a;
        colors[i * 4 + 3] = a;
        pos[i] = params.stops[i].position;
    }

    const CornerRadii cr = clamp_css_radii(params.radii, r.w, r.h);
    const bool has_r = cr.any();
    const float pad = has_r ? 1.0f : 0.0f;

    const auto& p = _impl->p_grad;
    const auto& gl = _impl->gl;

    _impl->use_program(p.prog);
    gl.UniformMatrix4fv(p.mvp, 1, GL_FALSE, _impl->mvp_mat);
    gl.Uniform4f(p.quad_rect, r.x - pad, r.y - pad, r.w + pad * 2.0f, r.h + pad * 2.0f);
    gl.Uniform4f(p.uv_rect, 0.0f, 0.0f, 1.0f, 1.0f);
    gl.Uniform2f(p.box_origin, r.x, r.y);
    gl.Uniform2f(p.box_center, r.x + r.w * 0.5f, r.y + r.h * 0.5f);
    gl.Uniform1i(p.kind, static_cast<int>(params.kind));
    gl.Uniform1i(p.repeating, params.repeating ? 1 : 0);
    gl.Uniform4f(p.geom, params.x0, params.y0, params.x1, params.y1);
    gl.Uniform1i(p.stop_count, n);
    gl.Uniform4fv(p.stop_colors, n, colors);
    gl.Uniform1fv(p.stop_pos, n, pos);
    gl.Uniform2f(p.half_size, r.w * 0.5f, r.h * 0.5f);
    gl.Uniform4f(p.radii, cr.tl, cr.tr, cr.br, cr.bl);
    gl.Uniform1i(p.has_radii, has_r ? 1 : 0);
    gl.Uniform1f(p.opacity, std::clamp(params.opacity, 0.0f, 1.0f));
    _impl->draw_unit_quad();
    return true;
#else
    (void)r; (void)params;
    return false;
#endif
}

bool GlGpuAccel::draw_linear_gradient(Rect r, float x0, float y0, float x1, float y1,
                                      const GpuGradientStop* stops, int stop_count,
                                      bool repeating, CornerRadii radii, float opacity) {
    if (!stops || stop_count <= 0) return false;
    GpuGradientParams gp;
    gp.kind = GpuGradientKind::Linear;
    gp.repeating = repeating;
    gp.x0 = x0; gp.y0 = y0; gp.x1 = x1; gp.y1 = y1;
    gp.stop_count = std::min(stop_count, kMaxGpuGradientStops);
    for (int i = 0; i < gp.stop_count; ++i) gp.stops[i] = stops[i];
    gp.radii = radii;
    gp.opacity = opacity;
    return draw_gradient(r, gp);
}

bool GlGpuAccel::draw_radial_gradient(Rect r, float cx, float cy, float rx, float ry,
                                      const GpuGradientStop* stops, int stop_count,
                                      bool repeating, CornerRadii radii, float opacity) {
    if (!stops || stop_count <= 0) return false;
    GpuGradientParams gp;
    gp.kind = GpuGradientKind::Radial;
    gp.repeating = repeating;
    gp.x0 = cx; gp.y0 = cy; gp.x1 = rx; gp.y1 = ry;
    gp.stop_count = std::min(stop_count, kMaxGpuGradientStops);
    for (int i = 0; i < gp.stop_count; ++i) gp.stops[i] = stops[i];
    gp.radii = radii;
    gp.opacity = opacity;
    return draw_gradient(r, gp);
}

bool GlGpuAccel::draw_conic_gradient(Rect r, float cx, float cy, float start_angle_rad,
                                     const GpuGradientStop* stops, int stop_count,
                                     bool repeating, CornerRadii radii, float opacity) {
    if (!stops || stop_count <= 0) return false;
    GpuGradientParams gp;
    gp.kind = GpuGradientKind::Conic;
    gp.repeating = repeating;
    gp.x0 = cx; gp.y0 = cy; gp.x1 = start_angle_rad; gp.y1 = 0.0f;
    gp.stop_count = std::min(stop_count, kMaxGpuGradientStops);
    for (int i = 0; i < gp.stop_count; ++i) gp.stops[i] = stops[i];
    gp.radii = radii;
    gp.opacity = opacity;
    return draw_gradient(r, gp);
}

// ----------------------------------------------------------------------------
// 5. GPU CSS Filter & Two-Pass Separable Gaussian Blur / backdrop-filter
// ----------------------------------------------------------------------------

bool GlGpuAccel::draw_filtered_texture(uint32_t tex_id, Rect r, const CssFilterParams& filter,
                                       float u0, float v0, float u1, float v1,
                                       CornerRadii radii, bool flip_y) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (!_impl->ready || !tex_id || r.empty()) return false;
    GpuTextureQuadParams qp;
    qp.tex_id = tex_id;
    qp.dst_rect = r;
    qp.u0 = u0; qp.v0 = v0; qp.u1 = u1; qp.v1 = v1;
    qp.flip_y = flip_y;
    qp.opacity = 1.0f; // opacity is carried inside filter.opacity
    qp.radii = radii;
    qp.filter = filter;
    return draw_gpu_texture_quad(qp);
#else
    (void)tex_id; (void)r; (void)filter; (void)u0; (void)v0; (void)u1; (void)v1; (void)radii; (void)flip_y;
    return false;
#endif
}

uint32_t GlGpuAccel::blur_texture_fbo(uint32_t src_tex, int width, int height,
                                      float sigma_px, bool half_res,
                                      float* out_u_max, float* out_v_max) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (!_impl->ready || !src_tex || width <= 0 || height <= 0) return 0;
    Impl::AutoScope scope(_impl.get());
    _impl->flush_batch();
    const bool exact_size = (out_u_max == nullptr && out_v_max == nullptr);
    int dst_w = 0, dst_h = 0;
    GLuint out_tex = _impl->run_separable_blur(static_cast<GLuint>(src_tex),
                                               width, height, width, height,
                                               std::max(0.0f, sigma_px), half_res,
                                               exact_size, dst_w, dst_h);
    if (out_tex) {
        if (out_u_max) *out_u_max = static_cast<float>(dst_w) / static_cast<float>(std::max(1, _impl->blur_alloc_w));
        if (out_v_max) *out_v_max = static_cast<float>(dst_h) / static_cast<float>(std::max(1, _impl->blur_alloc_h));
    }
    return static_cast<uint32_t>(out_tex);
#else
    (void)src_tex; (void)width; (void)height; (void)sigma_px; (void)half_res;
    (void)out_u_max; (void)out_v_max;
    return 0;
#endif
}

bool GlGpuAccel::draw_backdrop_blur(Rect r, float blur_radius_px, CornerRadii radii,
                                    float opacity, const CssFilterParams* extra_filter) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (!_impl->ready || r.empty() || opacity <= 0.0f) return false;
    if (!_impl->compute_supported && !_impl->gl.has_fbo()) return false;

    Impl::AutoScope scope(_impl.get());
    _impl->flush_batch();

    const int vw = _impl->vp_w;
    const int vh = _impl->vp_h;
    const float blur = std::max(0.0f, blur_radius_px);
    const int margin = std::clamp(static_cast<int>(std::ceil(std::min(blur, 64.0f) * 1.5f)), 0, 64);

    // Clamp capture region to viewport bounds
    const int rx0 = static_cast<int>(std::floor(r.x));
    const int ry0 = static_cast<int>(std::floor(r.y));
    const int rx1 = static_cast<int>(std::ceil(r.x + r.w));
    const int ry1 = static_cast<int>(std::ceil(r.y + r.h));

    if (rx1 <= 0 || ry1 <= 0 || rx0 >= vw || ry0 >= vh) return true;

    const int cap_x0 = std::clamp(rx0 - margin, 0, vw);
    const int cap_y0 = std::clamp(ry0 - margin, 0, vh);
    const int cap_x1 = std::clamp(rx1 + margin, 0, vw);
    const int cap_y1 = std::clamp(ry1 + margin, 0, vh);
    const int cap_w = cap_x1 - cap_x0;
    const int cap_h = cap_y1 - cap_y0;
    if (cap_w <= 0 || cap_h <= 0) return true;

    if (!_impl->ensure_capture_tex(cap_w, cap_h)) return false;

    // Copy current framebuffer pixels (OpenGL bottom-left origin) into capture_tex
    const int gl_y = std::max(0, vh - cap_y1);
    _impl->bind_tex0(_impl->capture_tex);
    glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, cap_x0, gl_y, cap_w, cap_h);

    GLuint result_tex = _impl->capture_tex;
    float tex_u_scale = static_cast<float>(cap_w) / static_cast<float>(_impl->capture_alloc_w);
    float tex_v_scale = static_cast<float>(cap_h) / static_cast<float>(_impl->capture_alloc_h);

    if (blur >= 0.5f) {
        int dst_w = 0, dst_h = 0;
        const GLuint blurred = _impl->run_separable_blur(_impl->capture_tex,
                                                         _impl->capture_alloc_w, _impl->capture_alloc_h,
                                                         cap_w, cap_h,
                                                         blur * 0.5f, true,
                                                         false, dst_w, dst_h);
        if (!blurred) return false;
        result_tex = blurred;
        tex_u_scale = static_cast<float>(dst_w) / static_cast<float>(_impl->blur_alloc_w);
        tex_v_scale = static_cast<float>(dst_h) / static_cast<float>(_impl->blur_alloc_h);
    }

    // Map destination rect r into captured subrect UVs (accounting for bottom-up GL framebuffer row order)
    const float inv_cw = 1.0f / static_cast<float>(cap_w);
    const float inv_ch = 1.0f / static_cast<float>(cap_h);
    const float u0 = std::clamp((r.x - static_cast<float>(cap_x0)) * inv_cw, 0.0f, 1.0f) * tex_u_scale;
    const float u1 = std::clamp((r.x + r.w - static_cast<float>(cap_x0)) * inv_cw, 0.0f, 1.0f) * tex_u_scale;
    const float v_top = std::clamp((static_cast<float>(cap_y1) - r.y) * inv_ch, 0.0f, 1.0f) * tex_v_scale;
    const float v_bot = std::clamp((static_cast<float>(cap_y1) - (r.y + r.h)) * inv_ch, 0.0f, 1.0f) * tex_v_scale;

    GpuTextureQuadParams qp;
    qp.tex_id = static_cast<uint32_t>(result_tex);
    qp.dst_rect = r;
    qp.u0 = u0;
    qp.v0 = v_top;
    qp.u1 = u1;
    qp.v1 = v_bot;
    qp.flip_y = false; // v_top -> v_bot already oriented for screen-space top-down Y
    qp.opacity = opacity;
    qp.radii = radii;
    qp.has_transform = true; // Align 1:1 with viewport-space framebuffer capture
    set_mat4_identity(qp.transform);
    if (extra_filter) qp.filter = *extra_filter;

    return _impl->draw_tex_composite_internal(qp);
#else
    (void)r; (void)blur_radius_px; (void)radii; (void)opacity; (void)extra_filter;
    return false;
#endif
}

// ----------------------------------------------------------------------------
// 6. Zero-Readback GPU WebGL / Canvas / External Texture Layer Compositor
// ----------------------------------------------------------------------------

bool GlGpuAccel::draw_blended_quad(uint32_t tex_id, Rect r, float opacity, BlendMode mode) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (!_impl->ready || !tex_id || r.empty() || !_impl->gl.ActiveTexture) return false;
    Impl::AutoScope scope(_impl.get());
    if (!_impl->ensure_blend_program()) return false;
    _impl->flush_batch();
    const int vw = _impl->vp_w, vh = _impl->vp_h;
    // The whole window is copied, because the quad may be transformed.
    if (!_impl->ensure_capture_tex(vw, vh)) return false;
    _impl->bind_tex0(_impl->capture_tex);
    glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, vw, vh);

    const auto& gl = _impl->gl;
    const auto& p = _impl->p_blend;
    gl.ActiveTexture(kGlTexture0 + 1);
    glBindTexture(GL_TEXTURE_2D, _impl->capture_tex);
    gl.ActiveTexture(kGlTexture0);
    _impl->bind_tex0(static_cast<GLuint>(tex_id));
    _impl->use_program(p.prog);
    gl.UniformMatrix4fv(p.mvp, 1, GL_FALSE, _impl->mvp_mat);
    gl.Uniform4f(p.quad_rect, r.x, r.y, r.w, r.h);
    gl.Uniform4f(p.uv_rect, 0.0f, 0.0f, 1.0f, 1.0f);
    gl.Uniform1i(p.tex, 0);
    gl.Uniform1i(p.backdrop, 1);
    gl.Uniform4f(p.region, 0.0f, 0.0f, 1.0f / static_cast<float>(_impl->capture_alloc_w),
                 1.0f / static_cast<float>(_impl->capture_alloc_h));
    gl.Uniform1i(p.mode, static_cast<int>(mode));
    gl.Uniform1f(p.opacity, std::clamp(opacity, 0.0f, 1.0f));
    glDisable(GL_BLEND); // the shader already includes the backdrop
    _impl->draw_unit_quad();
    glEnable(GL_BLEND);
    gl.ActiveTexture(kGlTexture0 + 1);
    glBindTexture(GL_TEXTURE_2D, 0);
    gl.ActiveTexture(kGlTexture0);
    return true;
#else
    (void)tex_id; (void)r; (void)opacity; (void)mode;
    return false;
#endif
}


bool GlGpuAccel::draw_gpu_texture_quad(const GpuTextureQuadParams& params) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (!_impl->ready) return false;
    Impl::AutoScope scope(_impl.get());
    return _impl->draw_tex_composite_internal(params);
#else
    (void)params;
    return false;
#endif
}

// ----------------------------------------------------------------------------
// 7. GPU Planar YUV420p (I420) / NV12 -> RGB Video Compositor
// ----------------------------------------------------------------------------

bool GlGpuAccel::upload_yuv420_frame(uint64_t video_key, const GpuYuvFrame& frame) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (!_impl->ready || frame.width <= 0 || frame.height <= 0) return false;
    if (!frame.y_plane || !frame.u_plane) return false;
    if (frame.format == GpuYuvFormat::I420 && !frame.v_plane) return false;

    Impl::AutoScope scope(_impl.get());

    // Evict least-recently-used slot if cache reaches capacity
    auto it = _impl->yuv_slots.find(video_key);
    if (it == _impl->yuv_slots.end() && static_cast<int>(_impl->yuv_slots.size()) >= kMaxYuvSlots) {
        auto oldest = _impl->yuv_slots.begin();
        for (auto cur = _impl->yuv_slots.begin(); cur != _impl->yuv_slots.end(); ++cur) {
            if (cur->second.last_used < oldest->second.last_used) oldest = cur;
        }
        _impl->destroy_yuv_slot(oldest->second);
        _impl->yuv_slots.erase(oldest);
    }

    YuvVideoSlot& slot = _impl->yuv_slots[video_key];
    const bool realloc_all = (slot.width != frame.width ||
                              slot.height != frame.height ||
                              slot.format != frame.format);

    if (realloc_all && slot.format != frame.format && slot.tex_v != 0) {
        glDeleteTextures(1, &slot.tex_v);
        slot.tex_v = 0;
    }

    const bool use_rg = (_impl->dialect != ShaderDialect::Glsl120);
    const GLint  r_ifmt  = use_rg ? static_cast<GLint>(kGlR8)  : static_cast<GLint>(kGlLuminance);
    const GLenum r_fmt   = use_rg ? kGlRed                     : kGlLuminance;
    const GLint  rg_ifmt = use_rg ? static_cast<GLint>(kGlRg8) : static_cast<GLint>(kGlLuminanceAlpha);
    const GLenum rg_fmt  = use_rg ? kGlRg                      : kGlLuminanceAlpha;

    const int cw = std::max(1, (frame.width + 1) / 2);
    const int ch = std::max(1, (frame.height + 1) / 2);

    _impl->gl.ActiveTexture(kGlTexture0);
    _impl->upload_plane_tex(slot.tex_y, frame.width, frame.height, frame.y_stride, 1,
                            frame.y_plane, realloc_all, r_ifmt, r_fmt);

    if (frame.format == GpuYuvFormat::I420) {
        _impl->upload_plane_tex(slot.tex_u, cw, ch, frame.u_stride, 1,
                                frame.u_plane, realloc_all, r_ifmt, r_fmt);
        _impl->upload_plane_tex(slot.tex_v, cw, ch, frame.v_stride, 1,
                                frame.v_plane, realloc_all, r_ifmt, r_fmt);
    } else {
        _impl->upload_plane_tex(slot.tex_u, cw, ch, frame.u_stride, 2,
                                frame.u_plane, realloc_all, rg_ifmt, rg_fmt);
    }

    slot.width      = frame.width;
    slot.height     = frame.height;
    slot.format     = frame.format;
    slot.matrix     = frame.matrix;
    slot.full_range = frame.full_range;
    slot.last_used  = ++_impl->yuv_lru_tick;
    return true;
#else
    (void)video_key; (void)frame;
    return false;
#endif
}

bool GlGpuAccel::draw_yuv420_video(uint64_t video_key, Rect r, CornerRadii radii,
                                   float opacity, float u0, float v0, float u1, float v1) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (!_impl->ready || r.empty() || opacity <= 0.0f) return false;
    auto it = _impl->yuv_slots.find(video_key);
    if (it == _impl->yuv_slots.end() || !it->second.tex_y || !it->second.tex_u) return false;

    YuvVideoSlot& slot = it->second;
    slot.last_used = ++_impl->yuv_lru_tick;

    Impl::AutoScope scope(_impl.get());
    if (!_impl->ensure_yuv_program()) return false;
    _impl->flush_batch();

    float yuv_mat[9]{};
    float yuv_off[3]{};
    build_yuv_matrix(slot.matrix, slot.full_range, yuv_mat, yuv_off);

    const CornerRadii cr = clamp_css_radii(radii, r.w, r.h);
    const bool has_r = cr.any();
    const auto& p = _impl->p_yuv;
    const auto& gl = _impl->gl;

    int nv12_mode = 0;
    if (slot.format == GpuYuvFormat::Nv12) {
        nv12_mode = (_impl->dialect != ShaderDialect::Glsl120) ? 1 : 2;
    }

    _impl->use_program(p.prog);
    gl.UniformMatrix4fv(p.mvp, 1, GL_FALSE, _impl->mvp_mat);
    gl.Uniform4f(p.quad_rect, r.x, r.y, r.w, r.h);
    gl.Uniform4f(p.uv_rect, u0, v0, u1, v1);
    gl.Uniform2f(p.box_origin, r.x, r.y);
    gl.Uniform2f(p.box_center, r.x + r.w * 0.5f, r.y + r.h * 0.5f);

    GLint prev_tex1 = 0, prev_tex2 = 0;
    gl.ActiveTexture(kGlTexture1);
    glGetIntegerv(kGlTextureBinding2D, &prev_tex1);
    glBindTexture(GL_TEXTURE_2D, slot.tex_u);
    gl.Uniform1i(p.tex_u, 1);

    gl.ActiveTexture(kGlTexture2);
    glGetIntegerv(kGlTextureBinding2D, &prev_tex2);
    glBindTexture(GL_TEXTURE_2D, (slot.format == GpuYuvFormat::I420) ? slot.tex_v : slot.tex_u);
    gl.Uniform1i(p.tex_v, 2);

    _impl->cur_tex0_valid = false;
    _impl->bind_tex0(slot.tex_y);
    gl.Uniform1i(p.tex_y, 0);

    gl.Uniform1i(p.is_nv12, nv12_mode);
    gl.UniformMatrix3fv(p.yuv_mat, 1, GL_FALSE, yuv_mat);
    gl.Uniform3f(p.yuv_offset, yuv_off[0], yuv_off[1], yuv_off[2]);
    gl.Uniform2f(p.half_size, r.w * 0.5f, r.h * 0.5f);
    gl.Uniform4f(p.radii, cr.tl, cr.tr, cr.br, cr.bl);
    gl.Uniform1i(p.has_radii, has_r ? 1 : 0);
    gl.Uniform1f(p.opacity, std::clamp(opacity, 0.0f, 1.0f));

    _impl->draw_unit_quad();

    gl.ActiveTexture(kGlTexture1);
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prev_tex1));
    gl.ActiveTexture(kGlTexture2);
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prev_tex2));
    gl.ActiveTexture(kGlTexture0);
    return true;
#else
    (void)video_key; (void)r; (void)radii; (void)opacity; (void)u0; (void)v0; (void)u1; (void)v1;
    return false;
#endif
}

void GlGpuAccel::release_yuv_video(uint64_t video_key) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (!_impl->ready) return;
    auto it = _impl->yuv_slots.find(video_key);
    if (it != _impl->yuv_slots.end()) {
        _impl->destroy_yuv_slot(it->second);
        _impl->yuv_slots.erase(it);
    }
#else
    (void)video_key;
#endif
}

// ----------------------------------------------------------------------------
// 8. GPU Glyph Atlas Text Shader
// ----------------------------------------------------------------------------

bool GlGpuAccel::draw_glyph_quads(uint32_t atlas_tex_id, const GpuGlyphQuad* quads, size_t count,
                                  bool single_channel_alpha, float opacity) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (!_impl->ready || !atlas_tex_id || !quads || count == 0 || opacity <= 0.0f) return false;
    const float op = std::clamp(opacity, 0.0f, 1.0f);
    Impl::AutoScope scope(_impl.get());
    _impl->set_batch_state(single_channel_alpha ? 2 : 1, static_cast<GLuint>(atlas_tex_id));
    for (size_t i = 0; i < count; ++i) {
        const GpuGlyphQuad& q = quads[i];
        const uint8_t a = clamp_u8(static_cast<float>(q.color.a) * op);
        if (a == 0) continue;
        _impl->push_batch_quad(q.x0, q.y0, q.x1, q.y1, q.u0, q.v0, q.u1, q.v1,
                               q.color.r, q.color.g, q.color.b, a);
    }
    return true;
#else
    (void)atlas_tex_id; (void)quads; (void)count; (void)single_channel_alpha; (void)opacity;
    return false;
#endif
}

} // namespace brwsr
