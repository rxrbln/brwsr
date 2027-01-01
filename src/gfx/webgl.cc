// Hardware-accelerated WebGL 1.0 & 2.0 rendering context (EGL/GLES3, krnl GL3.3+, and software fallback)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/webgl.h"
#include "gfx/gl_tex_retire.h"
#include "gfx/glsl_translate.h"

#include "core/str.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#if defined(BRWSR_KRNL)
#include <GL/gl.h>
#elif defined(BRWSR_HAS_GL)
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dirent.h>
#include <dlfcn.h>
#endif
#include <pthread.h>
#include <unistd.h>
#endif

namespace brwsr {

namespace {

// Common GL / WebGL constants (values identical across WebGL 1/2, GLES 2/3, OpenGL 3.3+)
constexpr uint32_t kGlNoError               = 0x0000u;
constexpr uint32_t kGlInvalidEnum           = 0x0500u;
constexpr uint32_t kGlInvalidValue          = 0x0501u;
constexpr uint32_t kGlInvalidOperation      = 0x0502u;
constexpr uint32_t kGlOutOfMemory           = 0x0505u;

constexpr uint64_t kMaxWebGlTexBytes        = 256ULL * 1024ULL * 1024ULL; // 256 MiB texture/readback cap
constexpr uint64_t kMaxWebGlBufferBytes     = 256ULL * 1024ULL * 1024ULL; // 256 MiB buffer cap

constexpr uint32_t kGlDepthBufferBit        = 0x00000100u;
[[maybe_unused]] constexpr uint32_t kGlStencilBufferBit      = 0x00000400u;
constexpr uint32_t kGlColorBufferBit        = 0x00004000u;

constexpr uint32_t kGlPoints                = 0x0000u;
constexpr uint32_t kGlLines                 = 0x0001u;
constexpr uint32_t kGlLineStrip             = 0x0003u;
constexpr uint32_t kGlTriangles             = 0x0004u;
constexpr uint32_t kGlTriangleStrip         = 0x0005u;
constexpr uint32_t kGlTriangleFan           = 0x0006u;

[[maybe_unused]] constexpr uint32_t kGlBack                  = 0x0405u;

constexpr uint32_t kGlCullFace              = 0x0B44u;
constexpr uint32_t kGlDepthRange            = 0x0B70u;
constexpr uint32_t kGlDepthTest             = 0x0B71u;
constexpr uint32_t kGlDepthClearValue       = 0x0B73u;
constexpr uint32_t kGlStencilTest           = 0x0B90u;
constexpr uint32_t kGlViewport              = 0x0BA2u;
constexpr uint32_t kGlDither                = 0x0BD0u;
constexpr uint32_t kGlBlend                 = 0x0BE2u;
constexpr uint32_t kGlScissorBox            = 0x0C10u;
constexpr uint32_t kGlScissorTest           = 0x0C11u;
constexpr uint32_t kGlColorClearValue       = 0x0C22u;
constexpr uint32_t kGlColorWritemask        = 0x0C23u;
constexpr uint32_t kGlUnpackRowLength       = 0x0CF2u;
constexpr uint32_t kGlUnpackSkipRows        = 0x0CF3u;
constexpr uint32_t kGlUnpackSkipPixels      = 0x0CF4u;
constexpr uint32_t kGlUnpackAlignment       = 0x0CF5u;
[[maybe_unused]] constexpr uint32_t kGlPackRowLength         = 0x0D02u;
[[maybe_unused]] constexpr uint32_t kGlPackSkipRows          = 0x0D03u;
[[maybe_unused]] constexpr uint32_t kGlPackSkipPixels        = 0x0D04u;
constexpr uint32_t kGlPackAlignment         = 0x0D05u;
constexpr uint32_t kGlMaxTextureSize        = 0x0D33u;
constexpr uint32_t kGlMaxViewportDims       = 0x0D3Au;
constexpr uint32_t kGlSubpixelBits          = 0x0D50u;
constexpr uint32_t kGlRedBits               = 0x0D52u;
constexpr uint32_t kGlGreenBits             = 0x0D53u;
constexpr uint32_t kGlBlueBits              = 0x0D54u;
constexpr uint32_t kGlAlphaBits             = 0x0D55u;
constexpr uint32_t kGlDepthBits             = 0x0D56u;
constexpr uint32_t kGlStencilBits           = 0x0D57u;
constexpr uint32_t kGlTexture2D             = 0x0DE1u;

constexpr uint32_t kGlByte                  = 0x1400u;
constexpr uint32_t kGlUnsignedByte          = 0x1401u;
constexpr uint32_t kGlShort                 = 0x1402u;
constexpr uint32_t kGlUnsignedShort         = 0x1403u;
constexpr uint32_t kGlInt                   = 0x1404u;
constexpr uint32_t kGlUnsignedInt           = 0x1405u;
constexpr uint32_t kGlFloat                 = 0x1406u;
constexpr uint32_t kGlHalfFloat             = 0x140Bu;
constexpr uint32_t kGlHalfFloatOes          = 0x8D61u;

constexpr uint32_t kGlColor                 = 0x1800u;
constexpr uint32_t kGlDepth                 = 0x1801u;
[[maybe_unused]] constexpr uint32_t kGlStencil               = 0x1802u;

constexpr uint32_t kGlDepthComponent        = 0x1902u;
constexpr uint32_t kGlRed                   = 0x1903u;
constexpr uint32_t kGlAlpha                 = 0x1906u;
constexpr uint32_t kGlRgb                   = 0x1907u;
constexpr uint32_t kGlRgba                  = 0x1908u;
constexpr uint32_t kGlLuminance             = 0x1909u;
constexpr uint32_t kGlLuminanceAlpha        = 0x190Au;

constexpr uint32_t kGlVendor                = 0x1F00u;
constexpr uint32_t kGlRenderer              = 0x1F01u;
constexpr uint32_t kGlVersion               = 0x1F02u;

[[maybe_unused]] constexpr uint32_t kGlNearest               = 0x2600u;
[[maybe_unused]] constexpr uint32_t kGlTextureMagFilter      = 0x2800u;
[[maybe_unused]] constexpr uint32_t kGlTextureMinFilter      = 0x2801u;
[[maybe_unused]] constexpr uint32_t kGlTextureWrapS          = 0x2802u;
[[maybe_unused]] constexpr uint32_t kGlTextureWrapT          = 0x2803u;
constexpr uint32_t kGlPolygonOffsetUnits    = 0x2A00u;
constexpr uint32_t kGlPolygonOffsetFill     = 0x8037u;
constexpr uint32_t kGlPolygonOffsetFactor   = 0x8038u;

constexpr uint32_t kGlBlendColor            = 0x8005u;
constexpr uint32_t kGlUnsignedShort4444     = 0x8033u;
constexpr uint32_t kGlUnsignedShort5551     = 0x8034u;
[[maybe_unused]] constexpr uint32_t kGlRgba8                 = 0x8058u;
[[maybe_unused]] constexpr uint32_t kGlTextureBinding2D      = 0x8069u;
constexpr uint32_t kGlUnpackSkipImages      = 0x806Du;
constexpr uint32_t kGlUnpackImageHeight     = 0x806Eu;
constexpr uint32_t kGlSampleAlphaToCoverage = 0x809Eu;
constexpr uint32_t kGlSampleCoverageCap     = 0x80A0u;
constexpr uint32_t kGlSampleCoverageValue   = 0x80AAu;
[[maybe_unused]] constexpr uint32_t kGlClampToEdge           = 0x812Fu;
constexpr uint32_t kGlDepthComponent16      = 0x81A5u;
constexpr uint32_t kGlDepthComponent24      = 0x81A6u;
[[maybe_unused]] constexpr uint32_t kGlDepthStencilAttach    = 0x821Au;
constexpr uint32_t kGlRg                    = 0x8227u;
constexpr uint32_t kGlRgInteger             = 0x8228u;
constexpr uint32_t kGlUnsignedShort565      = 0x8363u;
constexpr uint32_t kGlUnsignedInt2101010Rev = 0x8368u;
constexpr uint32_t kGlAliasedPointSizeRange = 0x846Du;
constexpr uint32_t kGlAliasedLineWidthRange = 0x846Eu;
constexpr uint32_t kGlTexture0              = 0x84C0u;
constexpr uint32_t kGlActiveTexture         = 0x84E0u;
constexpr uint32_t kGlMaxRenderbufferSize   = 0x84E8u;
constexpr uint32_t kGlDepthStencil          = 0x84F9u;
constexpr uint32_t kGlUnsignedInt248        = 0x84FAu;
constexpr uint32_t kGlFloat32UnsignedInt248Rev = 0x8DADu;
constexpr uint32_t kGlInt2101010Rev         = 0x8D9Fu;
constexpr uint32_t kGlFixed                 = 0x140Cu;
constexpr uint32_t kGlMaxCubeMapTextureSize = 0x851Cu;
constexpr uint32_t kGlVertexArrayBinding    = 0x85B5u;
constexpr uint32_t kGlMaxDrawBuffers        = 0x8824u;
constexpr uint32_t kGlRgba32f               = 0x8814u;
constexpr uint32_t kGlRgb32f                = 0x8815u;
constexpr uint32_t kGlRgba16f               = 0x881Au;
constexpr uint32_t kGlRgb16f                = 0x881Bu;
constexpr uint32_t kGlMaxVertexAttribs      = 0x8869u;
constexpr uint32_t kGlMaxTexImageUnits      = 0x8872u;
constexpr uint32_t kGlArrayBuffer           = 0x8892u;
constexpr uint32_t kGlElemArrayBuf          = 0x8893u;
constexpr uint32_t kGlArrayBufferBinding    = 0x8894u;
constexpr uint32_t kGlElemArrayBufBinding   = 0x8895u;
constexpr uint32_t kGlPixelPackBuffer       = 0x88EBu;
constexpr uint32_t kGlPixelUnpackBuffer     = 0x88ECu;
constexpr uint32_t kGlDepth24Stencil8       = 0x88F0u;
constexpr uint32_t kGlMaxUniformBufBindings = 0x8A2Fu;
constexpr uint32_t kGlFragmentShader        = 0x8B30u;
constexpr uint32_t kGlVertexShader          = 0x8B31u;
constexpr uint32_t kGlMaxVertexTexUnits     = 0x8B4Cu;
constexpr uint32_t kGlMaxCombinedTexUnits   = 0x8B4Du;
constexpr uint32_t kGlShaderType            = 0x8B4Fu;
constexpr uint32_t kGlCompileStatus         = 0x8B81u;
constexpr uint32_t kGlLinkStatus            = 0x8B82u;
constexpr uint32_t kGlValidateStatus        = 0x8B83u;
[[maybe_unused]] constexpr uint32_t kGlInfoLogLength         = 0x8B84u;
constexpr uint32_t kGlAttachedShaders       = 0x8B85u;
constexpr uint32_t kGlActiveUniforms        = 0x8B86u;
constexpr uint32_t kGlActiveAttributes      = 0x8B89u;
constexpr uint32_t kGlShadingLanguageVer    = 0x8B8Cu;
constexpr uint32_t kGlCurrentProgram        = 0x8B8Du;
constexpr uint32_t kGlUnsignedInt10F11F11F   = 0x8C3Bu;
constexpr uint32_t kGlUnsignedInt5999Rev    = 0x8C3Eu;
constexpr uint32_t kGlRasterizerDiscard     = 0x8C89u;
constexpr uint32_t kGlFramebufferBinding    = 0x8CA6u;
constexpr uint32_t kGlReadFramebuffer       = 0x8CA8u;
constexpr uint32_t kGlDrawFramebuffer       = 0x8CA9u;
constexpr uint32_t kGlReadFramebufferBind   = 0x8CAAu;
constexpr uint32_t kGlDepthComponent32f     = 0x8CACu;
constexpr uint32_t kGlFramebufferComplete   = 0x8CD5u;
constexpr uint32_t kGlMaxColorAttachments   = 0x8CDFu;
[[maybe_unused]] constexpr uint32_t kGlColorAttachment0      = 0x8CE0u;
[[maybe_unused]] constexpr uint32_t kGlDepthAttachment       = 0x8D00u;
[[maybe_unused]] constexpr uint32_t kGlStencilAttachment     = 0x8D20u;
constexpr uint32_t kGlFramebuffer           = 0x8D40u;
[[maybe_unused]] constexpr uint32_t kGlRenderbuffer          = 0x8D41u;
[[maybe_unused]] constexpr uint32_t kGlStencilIndex8         = 0x8D48u;
constexpr uint32_t kGlRedInteger            = 0x8D94u;
constexpr uint32_t kGlRgbInteger            = 0x8D98u;
constexpr uint32_t kGlRgbaInteger           = 0x8D99u;
constexpr uint32_t kGlLowFloat              = 0x8DF0u;
constexpr uint32_t kGlMediumFloat           = 0x8DF1u;
constexpr uint32_t kGlHighFloat             = 0x8DF2u;
constexpr uint32_t kGlLowInt                = 0x8DF3u;
constexpr uint32_t kGlMediumInt             = 0x8DF4u;
constexpr uint32_t kGlHighInt               = 0x8DF5u;
constexpr uint32_t kGlMaxVertexUniformVecs  = 0x8DFBu;
constexpr uint32_t kGlMaxVaryingVecs        = 0x8DFCu;
constexpr uint32_t kGlMaxFragUniformVecs    = 0x8DFDu;
constexpr uint32_t kGlMax3DTextureSize      = 0x8073u;
constexpr uint32_t kGlMaxArrayTexLayers     = 0x88FFu;
constexpr uint32_t kGlAlreadySignaled       = 0x911Au;
constexpr uint32_t kGlSignaled              = 0x9119u;
constexpr uint32_t kGlSyncStatus            = 0x9114u;
constexpr uint32_t kGlInvalidIndex          = 0xFFFFFFFFu;
constexpr uint32_t kGlLineWidthParam        = 0x0B21u;

// WebGL-specific enums
constexpr uint32_t kWebGlUnpackFlipY        = 0x9240u;
constexpr uint32_t kWebGlUnpackPremulAlpha  = 0x9241u;
constexpr uint32_t kWebGlUnpackColorspace   = 0x9243u;
constexpr uint32_t kWebGlUnmaskedVendor     = 0x9245u;
constexpr uint32_t kWebGlUnmaskedRenderer   = 0x9246u;

inline uint8_t f_to_u8(float v) {
    float c = std::clamp(v, 0.0f, 1.0f);
    return static_cast<uint8_t>(std::lround(c * 255.0f));
}

inline size_t pixel_bytes_per_pixel(uint32_t format, uint32_t type) {
    switch (type) {
    case kGlUnsignedShort565:
    case kGlUnsignedShort4444:
    case kGlUnsignedShort5551:
        return 2;
    case kGlUnsignedInt2101010Rev:
    case kGlUnsignedInt10F11F11F:
    case kGlUnsignedInt5999Rev:
    case kGlUnsignedInt248:
        return 4;
    case kGlFloat32UnsignedInt248Rev:
        return 8;
    default:
        break;
    }
    size_t comps = 0;
    switch (format) {
    case kGlRed:
    case kGlAlpha:
    case kGlLuminance:
    case kGlDepthComponent:
    case kGlRedInteger:
        comps = 1;
        break;
    case kGlRg:
    case kGlLuminanceAlpha:
    case kGlRgInteger:
    case kGlDepthStencil:
        comps = 2;
        break;
    case kGlRgb:
    case kGlRgbInteger:
        comps = 3;
        break;
    case kGlRgba:
    case kGlRgbaInteger:
        comps = 4;
        break;
    default:
        return 0;
    }
    size_t comp_sz = 0;
    switch (type) {
    case kGlByte:
    case kGlUnsignedByte:
        comp_sz = 1;
        break;
    case kGlShort:
    case kGlUnsignedShort:
    case kGlHalfFloat:
    case kGlHalfFloatOes:
        comp_sz = 2;
        break;
    case kGlInt:
    case kGlUnsignedInt:
    case kGlFloat:
        comp_sz = 4;
        break;
    default:
        return 0;
    }
    return comps * comp_sz;
}

[[maybe_unused]] inline void normalize_tex_format(uint32_t& internalformat, uint32_t& format, uint32_t& type, bool has_es3) {
    if (type == kGlHalfFloatOes && has_es3) {
        type = kGlHalfFloat;
    }
    if (!has_es3) return;

    // Normalize WebGL 1.0 unsized internalformats to sized ES 3.0 / GL 3.3 internalformats
    if (internalformat == kGlRgba) {
        if (type == kGlFloat) internalformat = kGlRgba32f;
        else if (type == kGlHalfFloat) internalformat = kGlRgba16f;
    } else if (internalformat == kGlRgb) {
        if (type == kGlFloat) internalformat = kGlRgb32f;
        else if (type == kGlHalfFloat) internalformat = kGlRgb16f;
    } else if (internalformat == kGlDepthComponent) {
        if (type == kGlUnsignedShort) internalformat = kGlDepthComponent16;
        else if (type == kGlFloat) internalformat = kGlDepthComponent32f;
        else internalformat = kGlDepthComponent24;
    } else if (internalformat == kGlDepthStencil) {
        internalformat = kGlDepth24Stencil8;
    }
    (void)format;
}

[[maybe_unused]] inline uint32_t normalize_rbo_format(uint32_t internalformat) {
    if (internalformat == kGlDepthStencil) return kGlDepth24Stencil8;
    return internalformat;
}

inline bool compute_pixel_transfer_bytes_2d(int w, int h, uint32_t format, uint32_t type,
                                            int align_in, int row_len, int skip_rows, int skip_pixels,
                                            uint64_t& out_bytes) {
    out_bytes = 0;
    if (w < 0 || h < 0 || w > 16384 || h > 16384) return false;
    if (w == 0 || h == 0) return true;
    const uint64_t bpp = static_cast<uint64_t>(pixel_bytes_per_pixel(format, type));
    if (bpp == 0) return false;
    const uint64_t align = static_cast<uint64_t>(std::clamp(align_in, 1, 8));
    const uint64_t row_px = (row_len > 0) ? static_cast<uint64_t>(row_len) : static_cast<uint64_t>(w);
    if (row_px > 65536ULL) return false;
    const uint64_t unaligned = row_px * bpp;
    const uint64_t stride = (unaligned + align - 1ULL) & ~(align - 1ULL);
    const uint64_t skip_r = static_cast<uint64_t>(std::max(0, skip_rows));
    const uint64_t skip_p = static_cast<uint64_t>(std::max(0, skip_pixels));
    if (skip_r > 65536ULL || skip_p > 65536ULL) return false;
    const uint64_t row_span = (skip_r + static_cast<uint64_t>(h - 1)) * stride;
    const uint64_t last_row = (skip_p + static_cast<uint64_t>(w)) * bpp;
    if (row_span > kMaxWebGlTexBytes || last_row > kMaxWebGlTexBytes - row_span) return false;
    const uint64_t need = row_span + last_row;
    if (need > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) return false;
    out_bytes = need;
    return true;
}

[[maybe_unused]] inline bool compute_pixel_transfer_bytes_3d(int w, int h, int depth, uint32_t format, uint32_t type,
                                            int align_in, int row_len, int img_height,
                                            int skip_rows, int skip_pixels, int skip_images,
                                            uint64_t& out_bytes) {
    out_bytes = 0;
    if (w < 0 || h < 0 || depth < 0 || w > 16384 || h > 16384 || depth > 2048) return false;
    if (w == 0 || h == 0 || depth == 0) return true;
    const uint64_t bpp = static_cast<uint64_t>(pixel_bytes_per_pixel(format, type));
    if (bpp == 0) return false;
    const uint64_t align = static_cast<uint64_t>(std::clamp(align_in, 1, 8));
    const uint64_t row_px = (row_len > 0) ? static_cast<uint64_t>(row_len) : static_cast<uint64_t>(w);
    const uint64_t img_h = (img_height > 0) ? static_cast<uint64_t>(img_height) : static_cast<uint64_t>(h);
    if (row_px > 65536ULL || img_h > 65536ULL) return false;
    const uint64_t unaligned = row_px * bpp;
    const uint64_t stride = (unaligned + align - 1ULL) & ~(align - 1ULL);
    const uint64_t img_bytes = stride * img_h;
    if (img_bytes > kMaxWebGlTexBytes) return false;
    const uint64_t skip_i = static_cast<uint64_t>(std::max(0, skip_images));
    const uint64_t skip_r = static_cast<uint64_t>(std::max(0, skip_rows));
    const uint64_t skip_p = static_cast<uint64_t>(std::max(0, skip_pixels));
    if (skip_i > 65536ULL || skip_r > 65536ULL || skip_p > 65536ULL) return false;
    const uint64_t images_before = skip_i + static_cast<uint64_t>(depth - 1);
    if (img_bytes > 0 && images_before > kMaxWebGlTexBytes / img_bytes) return false;
    const uint64_t slice_off = images_before * img_bytes;
    const uint64_t row_span = (skip_r + static_cast<uint64_t>(h - 1)) * stride;
    const uint64_t last_row = (skip_p + static_cast<uint64_t>(w)) * bpp;
    if (row_span > kMaxWebGlTexBytes - slice_off) return false;
    if (last_row > kMaxWebGlTexBytes - slice_off - row_span) return false;
    const uint64_t need = slice_off + row_span + last_row;
    if (need > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) return false;
    out_bytes = need;
    return true;
}

inline bool prepare_unpacked_pixels_2d(int w, int h, uint32_t format, uint32_t type,
                                       const uint8_t* data, size_t len,
                                       bool flip_y, bool premul_alpha,
                                       int unpack_align, int row_len, int skip_rows, int skip_pixels,
                                       std::vector<uint8_t>& out) {
    if (!flip_y && !premul_alpha) return false;
    if (!data || len == 0 || w <= 0 || h <= 0 || w > 16384 || h > 16384) return false;

    const uint64_t bpp = static_cast<uint64_t>(pixel_bytes_per_pixel(format, type));
    if (bpp == 0) return false;
    const uint64_t align = static_cast<uint64_t>(std::clamp(unpack_align, 1, 8));
    const uint64_t src_row_pixels = (row_len > 0) ? static_cast<uint64_t>(row_len) : static_cast<uint64_t>(w);
    if (src_row_pixels > 65536ULL) return false;
    const uint64_t unaligned = src_row_pixels * bpp;
    const uint64_t src_stride = (unaligned + align - 1ULL) & ~(align - 1ULL);
    const uint64_t dst_row_bytes64 = static_cast<uint64_t>(w) * bpp;
    const uint64_t total_bytes64 = dst_row_bytes64 * static_cast<uint64_t>(h);
    if (total_bytes64 == 0 || total_bytes64 > kMaxWebGlTexBytes ||
        total_bytes64 > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
        return false;
    }
    const uint64_t skip_r = static_cast<uint64_t>(std::max(0, skip_rows));
    const uint64_t skip_p = static_cast<uint64_t>(std::max(0, skip_pixels));
    if (skip_r > 65536ULL || skip_p > 65536ULL) return false;

    const size_t dst_row_bytes = static_cast<size_t>(dst_row_bytes64);
    out.assign(static_cast<size_t>(total_bytes64), 0);
    for (int y = 0; y < h; ++y) {
        const uint64_t src_y = flip_y ? static_cast<uint64_t>(h - 1 - y) : static_cast<uint64_t>(y);
        const uint64_t src_off64 = (skip_r + src_y) * src_stride + skip_p * bpp;
        uint8_t* dst = out.data() + static_cast<size_t>(y) * dst_row_bytes;
        if (src_off64 < static_cast<uint64_t>(len)) {
            const size_t src_off = static_cast<size_t>(src_off64);
            const size_t avail = len - src_off;
            std::memcpy(dst, data + src_off, std::min(dst_row_bytes, avail));
        }

        if (premul_alpha) {
            if (format == kGlRgba && type == kGlUnsignedByte) {
                for (int x = 0; x < w; ++x) {
                    uint8_t* p = dst + static_cast<size_t>(x) * 4u;
                    uint32_t a = p[3];
                    p[0] = static_cast<uint8_t>((static_cast<uint32_t>(p[0]) * a + 127u) / 255u);
                    p[1] = static_cast<uint8_t>((static_cast<uint32_t>(p[1]) * a + 127u) / 255u);
                    p[2] = static_cast<uint8_t>((static_cast<uint32_t>(p[2]) * a + 127u) / 255u);
                }
            } else if (format == kGlLuminanceAlpha && type == kGlUnsignedByte) {
                for (int x = 0; x < w; ++x) {
                    uint8_t* p = dst + static_cast<size_t>(x) * 2u;
                    uint32_t a = p[1];
                    p[0] = static_cast<uint8_t>((static_cast<uint32_t>(p[0]) * a + 127u) / 255u);
                }
            } else if (format == kGlRgba && type == kGlFloat) {
                for (int x = 0; x < w; ++x) {
                    float px[4];
                    std::memcpy(px, dst + static_cast<size_t>(x) * 16u, 16);
                    px[0] *= px[3];
                    px[1] *= px[3];
                    px[2] *= px[3];
                    std::memcpy(dst + static_cast<size_t>(x) * 16u, px, 16);
                }
            }
        }
    }
    return true;
}

[[maybe_unused]] inline void transpose_matrices(int cols, int rows, const float* src, size_t count, std::vector<float>& dst) {
    const size_t stride = static_cast<size_t>(cols) * static_cast<size_t>(rows);
    dst.resize(stride * count);
    for (size_t m = 0; m < count; ++m) {
        const float* in = src + m * stride;
        float* out = dst.data() + m * stride;
        for (int c = 0; c < cols; ++c) {
            for (int r = 0; r < rows; ++r) {
                out[static_cast<size_t>(r) * static_cast<size_t>(cols) + static_cast<size_t>(c)] =
                    in[static_cast<size_t>(c) * static_cast<size_t>(rows) + static_cast<size_t>(r)];
            }
        }
    }
}

// Software fallback shader parser helpers
void parse_glsl_decls(const std::string& src, const char* qualifier,
                      std::vector<std::pair<std::string, std::string>>& out) {
    size_t pos = 0;
    const size_t qlen = std::strlen(qualifier);
    while ((pos = src.find(qualifier, pos)) != std::string::npos) {
        bool ok_before = (pos == 0) || (!std::isalnum(static_cast<unsigned char>(src[pos - 1])) && src[pos - 1] != '_');
        pos += qlen;
        if (!ok_before || pos >= src.size() || !std::isspace(static_cast<unsigned char>(src[pos]))) continue;
        while (pos < src.size() && std::isspace(static_cast<unsigned char>(src[pos]))) ++pos;
        auto read_ident = [&]() -> std::string {
            while (pos < src.size() && std::isspace(static_cast<unsigned char>(src[pos]))) ++pos;
            size_t st = pos;
            while (pos < src.size() && (std::isalnum(static_cast<unsigned char>(src[pos])) || src[pos] == '_')) ++pos;
            return src.substr(st, pos - st);
        };
        std::string typ = read_ident();
        if (typ == "lowp" || typ == "mediump" || typ == "highp") typ = read_ident();
        std::string name = read_ident();
        if (!typ.empty() && !name.empty()) {
            bool dup = false;
            for (const auto& e : out) if (e.second == name) { dup = true; break; }
            if (!dup) out.emplace_back(std::move(typ), std::move(name));
        }
    }
}

bool parse_const_frag_color(const std::string& fs_src, float out[4]) {
    size_t p = fs_src.find("gl_FragColor");
    if (p == std::string::npos) return false;
    size_t v4 = fs_src.find("vec4", p);
    if (v4 == std::string::npos) return false;
    size_t lp = fs_src.find('(', v4);
    size_t rp = (lp != std::string::npos) ? fs_src.find(')', lp) : std::string::npos;
    if (lp == std::string::npos || rp == std::string::npos) return false;
    std::string args = fs_src.substr(lp + 1, rp - lp - 1);
    float vals[4] = {1, 1, 1, 1};
    int idx = 0;
    size_t start = 0;
    while (start < args.size() && idx < 4) {
        size_t comma = args.find(',', start);
        if (comma == std::string::npos) comma = args.size();
        std::string tok = trim(args.substr(start, comma - start));
        char* endp = nullptr;
        float fv = std::strtof(tok.c_str(), &endp);
        if (!endp || endp == tok.c_str()) return false;
        vals[idx++] = fv;
        start = comma + 1;
    }
    if (idx == 4) {
        for (int i = 0; i < 4; ++i) out[i] = vals[i];
        return true;
    }
    return false;
}

// ============================================================================
// Hardware GL Abstraction (Backend A: Linux EGL+GLES3, Backend B: krnl GL3.3+)
// ============================================================================

#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)

#if defined(BRWSR_KRNL)
using GlSyncT = GLsync;
#else
using GLenum     = uint32_t;
using GLboolean  = uint8_t;
using GLbitfield = uint32_t;
using GLint      = int32_t;
using GLuint     = uint32_t;
using GLsizei    = int32_t;
using GLfloat    = float;
using GLchar     = char;
using GLubyte    = uint8_t;
using GLintptr   = ptrdiff_t;
using GLsizeiptr = ptrdiff_t;
using GLuint64   = uint64_t;
using GlSyncT    = void*;
#endif

struct GlApi {
    // Queries & state
    GLenum (*GetError)() = nullptr;
    const GLubyte* (*GetString)(GLenum) = nullptr;
    void (*GetIntegerv)(GLenum, GLint*) = nullptr;
    void (*GetFloatv)(GLenum, GLfloat*) = nullptr;
    GLboolean (*IsEnabled)(GLenum) = nullptr;
    void (*Viewport)(GLint, GLint, GLsizei, GLsizei) = nullptr;
    void (*Scissor)(GLint, GLint, GLsizei, GLsizei) = nullptr;
    void (*ClearColor)(GLfloat, GLfloat, GLfloat, GLfloat) = nullptr;
    void (*ClearDepthf)(GLfloat) = nullptr;
    void (*ClearStencil)(GLint) = nullptr;
    void (*Clear)(GLbitfield) = nullptr;
    void (*ClearBufferfv)(GLenum, GLint, const GLfloat*) = nullptr;
    void (*ClearBufferiv)(GLenum, GLint, const GLint*) = nullptr;
    void (*ClearBufferuiv)(GLenum, GLint, const GLuint*) = nullptr;
    void (*ClearBufferfi)(GLenum, GLint, GLfloat, GLint) = nullptr;
    void (*Enable)(GLenum) = nullptr;
    void (*Disable)(GLenum) = nullptr;
    void (*BlendFunc)(GLenum, GLenum) = nullptr;
    void (*BlendFuncSeparate)(GLenum, GLenum, GLenum, GLenum) = nullptr;
    void (*BlendEquation)(GLenum) = nullptr;
    void (*BlendEquationSeparate)(GLenum, GLenum) = nullptr;
    void (*BlendColor)(GLfloat, GLfloat, GLfloat, GLfloat) = nullptr;
    void (*DepthFunc)(GLenum) = nullptr;
    void (*DepthMask)(GLboolean) = nullptr;
    void (*DepthRangef)(GLfloat, GLfloat) = nullptr;
    void (*ColorMask)(GLboolean, GLboolean, GLboolean, GLboolean) = nullptr;
    void (*CullFace)(GLenum) = nullptr;
    void (*FrontFace)(GLenum) = nullptr;
    void (*LineWidth)(GLfloat) = nullptr;
    void (*PolygonOffset)(GLfloat, GLfloat) = nullptr;
    void (*StencilFunc)(GLenum, GLint, GLuint) = nullptr;
    void (*StencilFuncSeparate)(GLenum, GLenum, GLint, GLuint) = nullptr;
    void (*StencilOp)(GLenum, GLenum, GLenum) = nullptr;
    void (*StencilOpSeparate)(GLenum, GLenum, GLenum, GLenum) = nullptr;
    void (*StencilMask)(GLuint) = nullptr;
    void (*StencilMaskSeparate)(GLenum, GLuint) = nullptr;
    void (*SampleCoverage)(GLfloat, GLboolean) = nullptr;
    void (*Hint)(GLenum, GLenum) = nullptr;
    void (*Flush)() = nullptr;
    void (*Finish)() = nullptr;
    void (*PixelStorei)(GLenum, GLint) = nullptr;

    // Buffers & VAOs
    void (*GenBuffers)(GLsizei, GLuint*) = nullptr;
    void (*DeleteBuffers)(GLsizei, const GLuint*) = nullptr;
    void (*BindBuffer)(GLenum, GLuint) = nullptr;
    void (*BufferData)(GLenum, GLsizeiptr, const void*, GLenum) = nullptr;
    void (*BufferSubData)(GLenum, GLintptr, GLsizeiptr, const void*) = nullptr;
    void (*BindBufferBase)(GLenum, GLuint, GLuint) = nullptr;
    void (*BindBufferRange)(GLenum, GLuint, GLuint, GLintptr, GLsizeiptr) = nullptr;
    void (*CopyBufferSubData)(GLenum, GLenum, GLintptr, GLintptr, GLsizeiptr) = nullptr;
    void (*GenVertexArrays)(GLsizei, GLuint*) = nullptr;
    void (*DeleteVertexArrays)(GLsizei, const GLuint*) = nullptr;
    void (*BindVertexArray)(GLuint) = nullptr;

    // Shaders & programs
    GLuint (*CreateShader)(GLenum) = nullptr;
    void (*DeleteShader)(GLuint) = nullptr;
    void (*ShaderSource)(GLuint, GLsizei, const GLchar* const*, const GLint*) = nullptr;
    void (*CompileShader)(GLuint) = nullptr;
    void (*GetShaderiv)(GLuint, GLenum, GLint*) = nullptr;
    void (*GetShaderInfoLog)(GLuint, GLsizei, GLsizei*, GLchar*) = nullptr;
    void (*GetShaderPrecisionFormat)(GLenum, GLenum, GLint*, GLint*) = nullptr;
    GLuint (*CreateProgram)() = nullptr;
    void (*DeleteProgram)(GLuint) = nullptr;
    void (*AttachShader)(GLuint, GLuint) = nullptr;
    void (*DetachShader)(GLuint, GLuint) = nullptr;
    void (*LinkProgram)(GLuint) = nullptr;
    void (*ValidateProgram)(GLuint) = nullptr;
    void (*UseProgram)(GLuint) = nullptr;
    void (*GetProgramiv)(GLuint, GLenum, GLint*) = nullptr;
    void (*GetProgramInfoLog)(GLuint, GLsizei, GLsizei*, GLchar*) = nullptr;
    void (*BindAttribLocation)(GLuint, GLuint, const GLchar*) = nullptr;
    GLint (*GetAttribLocation)(GLuint, const GLchar*) = nullptr;
    GLint (*GetUniformLocation)(GLuint, const GLchar*) = nullptr;
    void (*GetActiveAttrib)(GLuint, GLuint, GLsizei, GLsizei*, GLint*, GLenum*, GLchar*) = nullptr;
    void (*GetActiveUniform)(GLuint, GLuint, GLsizei, GLsizei*, GLint*, GLenum*, GLchar*) = nullptr;
    GLuint (*GetUniformBlockIndex)(GLuint, const GLchar*) = nullptr;
    void (*UniformBlockBinding)(GLuint, GLuint, GLuint) = nullptr;
    void (*GetActiveUniformBlockiv)(GLuint, GLuint, GLenum, GLint*) = nullptr;

    // Vertex attribs
    void (*EnableVertexAttribArray)(GLuint) = nullptr;
    void (*DisableVertexAttribArray)(GLuint) = nullptr;
    void (*VertexAttribPointer)(GLuint, GLint, GLenum, GLboolean, GLsizei, const void*) = nullptr;
    void (*VertexAttribIPointer)(GLuint, GLint, GLenum, GLsizei, const void*) = nullptr;
    void (*VertexAttribDivisor)(GLuint, GLuint) = nullptr;
    void (*VertexAttrib1f)(GLuint, GLfloat) = nullptr;
    void (*VertexAttrib2f)(GLuint, GLfloat, GLfloat) = nullptr;
    void (*VertexAttrib3f)(GLuint, GLfloat, GLfloat, GLfloat) = nullptr;
    void (*VertexAttrib4f)(GLuint, GLfloat, GLfloat, GLfloat, GLfloat) = nullptr;

    // Uniforms
    void (*Uniform1f)(GLint, GLfloat) = nullptr;
    void (*Uniform2f)(GLint, GLfloat, GLfloat) = nullptr;
    void (*Uniform3f)(GLint, GLfloat, GLfloat, GLfloat) = nullptr;
    void (*Uniform4f)(GLint, GLfloat, GLfloat, GLfloat, GLfloat) = nullptr;
    void (*Uniform1fv)(GLint, GLsizei, const GLfloat*) = nullptr;
    void (*Uniform2fv)(GLint, GLsizei, const GLfloat*) = nullptr;
    void (*Uniform3fv)(GLint, GLsizei, const GLfloat*) = nullptr;
    void (*Uniform4fv)(GLint, GLsizei, const GLfloat*) = nullptr;
    void (*Uniform1i)(GLint, GLint) = nullptr;
    void (*Uniform2i)(GLint, GLint, GLint) = nullptr;
    void (*Uniform3i)(GLint, GLint, GLint, GLint) = nullptr;
    void (*Uniform4i)(GLint, GLint, GLint, GLint, GLint) = nullptr;
    void (*Uniform1iv)(GLint, GLsizei, const GLint*) = nullptr;
    void (*Uniform2iv)(GLint, GLsizei, const GLint*) = nullptr;
    void (*Uniform3iv)(GLint, GLsizei, const GLint*) = nullptr;
    void (*Uniform4iv)(GLint, GLsizei, const GLint*) = nullptr;
    void (*Uniform1uiv)(GLint, GLsizei, const GLuint*) = nullptr;
    void (*Uniform2uiv)(GLint, GLsizei, const GLuint*) = nullptr;
    void (*Uniform3uiv)(GLint, GLsizei, const GLuint*) = nullptr;
    void (*Uniform4uiv)(GLint, GLsizei, const GLuint*) = nullptr;
    void (*UniformMatrix2fv)(GLint, GLsizei, GLboolean, const GLfloat*) = nullptr;
    void (*UniformMatrix3fv)(GLint, GLsizei, GLboolean, const GLfloat*) = nullptr;
    void (*UniformMatrix4fv)(GLint, GLsizei, GLboolean, const GLfloat*) = nullptr;
    void (*UniformMatrix2x3fv)(GLint, GLsizei, GLboolean, const GLfloat*) = nullptr;
    void (*UniformMatrix3x2fv)(GLint, GLsizei, GLboolean, const GLfloat*) = nullptr;
    void (*UniformMatrix2x4fv)(GLint, GLsizei, GLboolean, const GLfloat*) = nullptr;
    void (*UniformMatrix4x2fv)(GLint, GLsizei, GLboolean, const GLfloat*) = nullptr;
    void (*UniformMatrix3x4fv)(GLint, GLsizei, GLboolean, const GLfloat*) = nullptr;
    void (*UniformMatrix4x3fv)(GLint, GLsizei, GLboolean, const GLfloat*) = nullptr;

    // Textures & samplers
    void (*GenTextures)(GLsizei, GLuint*) = nullptr;
    void (*DeleteTextures)(GLsizei, const GLuint*) = nullptr;
    void (*BindTexture)(GLenum, GLuint) = nullptr;
    void (*ActiveTexture)(GLenum) = nullptr;
    void (*TexImage2D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void*) = nullptr;
    void (*TexSubImage2D)(GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const void*) = nullptr;
    void (*TexStorage2D)(GLenum, GLsizei, GLenum, GLsizei, GLsizei) = nullptr;
    void (*TexStorage3D)(GLenum, GLsizei, GLenum, GLsizei, GLsizei, GLsizei) = nullptr;
    void (*TexImage3D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLsizei, GLint, GLenum, GLenum, const void*) = nullptr;
    void (*TexSubImage3D)(GLenum, GLint, GLint, GLint, GLint, GLsizei, GLsizei, GLsizei, GLenum, GLenum, const void*) = nullptr;
    void (*CompressedTexImage2D)(GLenum, GLint, GLenum, GLsizei, GLsizei, GLint, GLsizei, const void*) = nullptr;
    void (*CopyTexImage2D)(GLenum, GLint, GLenum, GLint, GLint, GLsizei, GLsizei, GLint) = nullptr;
    void (*CopyTexSubImage2D)(GLenum, GLint, GLint, GLint, GLint, GLint, GLsizei, GLsizei) = nullptr;
    void (*TexParameteri)(GLenum, GLenum, GLint) = nullptr;
    void (*TexParameterf)(GLenum, GLenum, GLfloat) = nullptr;
    void (*GenerateMipmap)(GLenum) = nullptr;
    void (*GenSamplers)(GLsizei, GLuint*) = nullptr;
    void (*DeleteSamplers)(GLsizei, const GLuint*) = nullptr;
    void (*BindSampler)(GLuint, GLuint) = nullptr;
    void (*SamplerParameteri)(GLuint, GLenum, GLint) = nullptr;
    void (*SamplerParameterf)(GLuint, GLenum, GLfloat) = nullptr;

    // FBOs & RBOs
    void (*GenFramebuffers)(GLsizei, GLuint*) = nullptr;
    void (*DeleteFramebuffers)(GLsizei, const GLuint*) = nullptr;
    void (*BindFramebuffer)(GLenum, GLuint) = nullptr;
    void (*FramebufferTexture2D)(GLenum, GLenum, GLenum, GLuint, GLint) = nullptr;
    void (*FramebufferTextureLayer)(GLenum, GLenum, GLuint, GLint, GLint) = nullptr;
    void (*FramebufferRenderbuffer)(GLenum, GLenum, GLenum, GLuint) = nullptr;
    GLenum (*CheckFramebufferStatus)(GLenum) = nullptr;
    void (*BlitFramebuffer)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum) = nullptr;
    void (*DrawBuffers)(GLsizei, const GLenum*) = nullptr;
    void (*ReadBuffer)(GLenum) = nullptr;
    void (*InvalidateFramebuffer)(GLenum, GLsizei, const GLenum*) = nullptr;
    void (*GenRenderbuffers)(GLsizei, GLuint*) = nullptr;
    void (*DeleteRenderbuffers)(GLsizei, const GLuint*) = nullptr;
    void (*BindRenderbuffer)(GLenum, GLuint) = nullptr;
    void (*RenderbufferStorage)(GLenum, GLenum, GLsizei, GLsizei) = nullptr;
    void (*RenderbufferStorageMultisample)(GLenum, GLsizei, GLenum, GLsizei, GLsizei) = nullptr;

    // Draw & readback
    void (*DrawArrays)(GLenum, GLint, GLsizei) = nullptr;
    void (*DrawElements)(GLenum, GLsizei, GLenum, const void*) = nullptr;
    void (*DrawArraysInstanced)(GLenum, GLint, GLsizei, GLsizei) = nullptr;
    void (*DrawElementsInstanced)(GLenum, GLsizei, GLenum, const void*, GLsizei) = nullptr;
    void (*DrawRangeElements)(GLenum, GLuint, GLuint, GLsizei, GLenum, const void*) = nullptr;
    void (*ReadPixels)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void*) = nullptr;

    // Queries & Sync
    void (*GenQueries)(GLsizei, GLuint*) = nullptr;
    void (*DeleteQueries)(GLsizei, const GLuint*) = nullptr;
    void (*BeginQuery)(GLenum, GLuint) = nullptr;
    void (*EndQuery)(GLenum) = nullptr;
    void (*GetQueryObjectuiv)(GLuint, GLenum, GLuint*) = nullptr;
    GlSyncT (*FenceSync)(GLenum, GLbitfield) = nullptr;
    void (*DeleteSync)(GlSyncT) = nullptr;
    GLenum (*ClientWaitSync)(GlSyncT, GLbitfield, GLuint64) = nullptr;
    void (*GetSynciv)(GlSyncT, GLenum, GLsizei, GLsizei*, GLint*) = nullptr;
};

#if !defined(BRWSR_KRNL)
// ============================================================================
// Backend A: Linux dynamic EGL + OpenGL ES 3.0 (headless & windowed safe)
// ============================================================================

using EGLDisplay = void*;
using EGLConfig  = void*;
using EGLContext = void*;
using EGLSurface = void*;
using EGLNativeDisplayType = void*;
using EGLint     = int32_t;
using EGLBoolean = uint32_t;
using EGLenum    = uint32_t;
using EGLAttrib  = intptr_t;

constexpr EGLDisplay kEglNoDisplay = nullptr;
constexpr EGLContext kEglNoContext = nullptr;
constexpr EGLSurface kEglNoSurface = nullptr;
constexpr EGLNativeDisplayType kEglDefaultDisplay = nullptr;
constexpr EGLint kEglNone                      = 0x3038;
constexpr EGLint kEglAlphaSize                 = 0x3021;
constexpr EGLint kEglBlueSize                  = 0x3022;
constexpr EGLint kEglGreenSize                 = 0x3023;
constexpr EGLint kEglRedSize                   = 0x3024;
constexpr EGLint kEglDepthSize                 = 0x3025;
constexpr EGLint kEglStencilSize               = 0x3026;
constexpr EGLint kEglSurfaceType               = 0x3033;
constexpr EGLint kEglPbufferBit                = 0x0001;
constexpr EGLint kEglRenderableType            = 0x3040;
constexpr EGLint kEglOpenglEs2Bit              = 0x0004;
constexpr EGLint kEglOpenglEs3Bit              = 0x0040;
constexpr EGLint kEglExtensions                = 0x3055;
constexpr EGLint kEglHeight                    = 0x3056;
constexpr EGLint kEglWidth                     = 0x3057;
constexpr EGLint kEglDraw                      = 0x3059;
constexpr EGLint kEglRead                      = 0x305A;
constexpr EGLint kEglContextClientVersion      = 0x3098;
constexpr EGLint kEglContextMinorVersion       = 0x30FB;
constexpr EGLenum kEglOpenglEsApi              = 0x30A0;
constexpr EGLenum kEglPlatformDeviceExt        = 0x313F;
constexpr EGLenum kEglPlatformSurfacelessMesa  = 0x31DD;
constexpr EGLint  kEglDrmDeviceFileExt         = 0x3233;

// Fast pre-check before dlopen("libEGL.so.1") to avoid Mesa/libEGL_amber stderr spam
// and llvmpipe startup overhead on headless/sandboxed Linux machines with no GPU display/DRM access.
#ifndef _WIN32
bool has_accessible_egl_target() {
    if (const char* sw = std::getenv("BRWSR_WEBGL_SW"); sw && sw[0] == '1') {
        return false;
    }
    if (const char* dpy = std::getenv("DISPLAY"); dpy && dpy[0] != '\0') {
        return true;
    }
    if (const char* wl = std::getenv("WAYLAND_DISPLAY"); wl && wl[0] != '\0') {
        return true;
    }
    if (const char* force_sw = std::getenv("LIBGL_ALWAYS_SOFTWARE"); force_sw && force_sw[0] == '1') {
        return true;
    }
    if (::access("/dev/nvidia0", R_OK | W_OK) == 0) {
        return true;
    }
    DIR* dir = ::opendir("/dev/dri");
    if (!dir) return false;
    bool found_hw = false;
    while (struct dirent* ent = ::readdir(dir)) {
        const char* name = ent->d_name;
        if (std::strncmp(name, "renderD", 7) != 0 && std::strncmp(name, "card", 4) != 0) continue;
        char dev_path[128];
        if (std::snprintf(dev_path, sizeof(dev_path), "/dev/dri/%s", name) <= 0) continue;
        if (::access(dev_path, R_OK | W_OK) != 0) continue;

        // Ignore virtual/faux GEM nodes (vgem, vkms, faux) that cannot provide real GPU EGL.
        char sys_path[160];
        char link_buf[256];
        if (std::snprintf(sys_path, sizeof(sys_path), "/sys/class/drm/%s", name) > 0) {
            ssize_t n = ::readlink(sys_path, link_buf, sizeof(link_buf) - 1);
            if (n > 0) {
                link_buf[n] = '\0';
                if (std::strstr(link_buf, "/vgem/") || std::strstr(link_buf, "/vkms/") ||
                    std::strstr(link_buf, "/faux/")) {
                    continue;
                }
            }
        }
        found_hw = true;
        break;
    }
    ::closedir(dir);
    return found_hw;
}
#endif

template <typename Fn>
inline void assign_proc(Fn& dst, void* ptr) {
    static_assert(sizeof(Fn) == sizeof(void*));
    std::memcpy(&dst, &ptr, sizeof(Fn));
}

struct EglRuntime {
    bool attempted = false;
    bool ready = false;
    bool has_es3 = false;
    bool surfaceless = false;
#ifdef _WIN32
    HMODULE angle = nullptr;
#else
    void* egl_lib = nullptr;
    void* gles_lib = nullptr;
#endif
    EGLDisplay dpy = kEglNoDisplay;
    EGLConfig cfg = nullptr;
    EGLSurface pbuffer = kEglNoSurface;

    EGLDisplay (*eglGetDisplay)(EGLNativeDisplayType) = nullptr;
    EGLDisplay (*eglGetPlatformDisplay)(EGLenum, void*, const EGLAttrib*) = nullptr;
    EGLDisplay (*eglGetPlatformDisplayEXT)(EGLenum, void*, const EGLint*) = nullptr;
    EGLBoolean (*eglQueryDevicesEXT)(EGLint, void**, EGLint*) = nullptr;
    const char* (*eglQueryDeviceStringEXT)(void*, EGLint) = nullptr;
    EGLBoolean (*eglInitialize)(EGLDisplay, EGLint*, EGLint*) = nullptr;
    EGLBoolean (*eglBindAPI)(EGLenum) = nullptr;
    EGLBoolean (*eglChooseConfig)(EGLDisplay, const EGLint*, EGLConfig*, EGLint, EGLint*) = nullptr;
    EGLContext (*eglCreateContext)(EGLDisplay, EGLConfig, EGLContext, const EGLint*) = nullptr;
    EGLSurface (*eglCreatePbufferSurface)(EGLDisplay, EGLConfig, const EGLint*) = nullptr;
    EGLBoolean (*eglMakeCurrent)(EGLDisplay, EGLSurface, EGLSurface, EGLContext) = nullptr;
    EGLDisplay (*eglGetCurrentDisplay)() = nullptr;
    EGLSurface (*eglGetCurrentSurface)(EGLint) = nullptr;
    EGLContext (*eglGetCurrentContext)() = nullptr;
    EGLBoolean (*eglDestroySurface)(EGLDisplay, EGLSurface) = nullptr;
    EGLBoolean (*eglDestroyContext)(EGLDisplay, EGLContext) = nullptr;
    const char* (*eglQueryString)(EGLDisplay, EGLint) = nullptr;
    void* (*eglGetProcAddress)(const char*) = nullptr;

    // Optional GLX save/restore for SDL2 X11 windowed coexistence
    void* (*glXGetCurrentDisplay)() = nullptr;
    uintptr_t (*glXGetCurrentDrawable)() = nullptr;
    uintptr_t (*glXGetCurrentReadDrawable)() = nullptr;
    void* (*glXGetCurrentContext)() = nullptr;
    int (*glXMakeContextCurrent)(void*, uintptr_t, uintptr_t, void*) = nullptr;

    GlApi gl;

    void* resolve_gl(const char* name) const {
        void* p = eglGetProcAddress ? eglGetProcAddress(name) : nullptr;
#ifdef _WIN32
        if (!p) p = reinterpret_cast<void*>(GetProcAddress(angle, name));
#else
        if (!p && gles_lib) p = dlsym(gles_lib, name);
#endif
        return p;
    }

    bool init_locked() {
        if (attempted) return ready;
        attempted = true;

#ifdef _WIN32
        if (const char* sw = std::getenv("BRWSR_WEBGL_SW"); sw && sw[0] == '1') return false;
        // Avalonia's ANGLE build exports EGL and GLES from a single DLL.
        angle = LoadLibraryExW(L"av_libglesv2.dll", nullptr,
                               LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!angle) {
            const DWORD error = GetLastError();
            if (std::getenv("BRWSR_WEBGL_TRACE"))
                std::fprintf(stderr, "[webgl] ANGLE load failed (Windows error %lu)\n", error);
            return false;
        }
#define LOAD_EGL(name) assign_proc(egl##name, reinterpret_cast<void*>(GetProcAddress(angle, "EGL_" #name)))
#else
        if (!has_accessible_egl_target()) return false;

        egl_lib = dlopen("libEGL.so.1", RTLD_LAZY | RTLD_LOCAL);
        if (!egl_lib) egl_lib = dlopen("libEGL.so", RTLD_LAZY | RTLD_LOCAL);
        gles_lib = dlopen("libGLESv2.so.2", RTLD_LAZY | RTLD_LOCAL);
        if (!gles_lib) gles_lib = dlopen("libGLESv2.so", RTLD_LAZY | RTLD_LOCAL);
        if (!egl_lib || !gles_lib) return false;
#define LOAD_EGL(name) assign_proc(egl##name, dlsym(egl_lib, "egl" #name))
#endif

        LOAD_EGL(GetDisplay);
        LOAD_EGL(GetPlatformDisplay);
        LOAD_EGL(Initialize);
        LOAD_EGL(BindAPI);
        LOAD_EGL(ChooseConfig);
        LOAD_EGL(CreateContext);
        LOAD_EGL(CreatePbufferSurface);
        LOAD_EGL(MakeCurrent);
        LOAD_EGL(GetCurrentDisplay);
        LOAD_EGL(GetCurrentSurface);
        LOAD_EGL(GetCurrentContext);
        LOAD_EGL(DestroySurface);
        LOAD_EGL(DestroyContext);
        LOAD_EGL(QueryString);
        LOAD_EGL(GetProcAddress);
#undef LOAD_EGL
        if (!eglGetDisplay || !eglInitialize || !eglBindAPI || !eglChooseConfig ||
            !eglCreateContext || !eglMakeCurrent || !eglDestroyContext || !eglGetCurrentContext) {
            return false;
        }
        if (eglGetProcAddress) {
            assign_proc(eglGetPlatformDisplayEXT, eglGetProcAddress("eglGetPlatformDisplayEXT"));
            assign_proc(eglQueryDevicesEXT, eglGetProcAddress("eglQueryDevicesEXT"));
            assign_proc(eglQueryDeviceStringEXT, eglGetProcAddress("eglQueryDeviceStringEXT"));
        }

#ifndef _WIN32
        // Probe optional GLX symbols in case host SDL2 window uses GLX on X11
        assign_proc(glXGetCurrentDisplay, dlsym(RTLD_DEFAULT, "glXGetCurrentDisplay"));
        assign_proc(glXGetCurrentDrawable, dlsym(RTLD_DEFAULT, "glXGetCurrentDrawable"));
        assign_proc(glXGetCurrentReadDrawable, dlsym(RTLD_DEFAULT, "glXGetCurrentReadDrawable"));
        assign_proc(glXGetCurrentContext, dlsym(RTLD_DEFAULT, "glXGetCurrentContext"));
        assign_proc(glXMakeContextCurrent, dlsym(RTLD_DEFAULT, "glXMakeContextCurrent"));
#endif

        auto try_display = [&](EGLDisplay cand) -> bool {
            if (cand == kEglNoDisplay) return false;
            EGLint maj = 0, min = 0;
            if (!eglInitialize(cand, &maj, &min)) return false;
            if (!eglBindAPI(kEglOpenglEsApi)) return false;

            const char* exts = eglQueryString ? eglQueryString(cand, kEglExtensions) : nullptr;
            bool is_surfaceless = exts && (std::strstr(exts, "EGL_KHR_surfaceless_context") != nullptr);
            bool no_cfg_ok = exts && (std::strstr(exts, "EGL_KHR_no_config_context") != nullptr);

            const EGLint cfgs[][17] = {
                { kEglSurfaceType, kEglPbufferBit, kEglRenderableType, kEglOpenglEs3Bit,
                  kEglRedSize, 8, kEglGreenSize, 8, kEglBlueSize, 8, kEglAlphaSize, 8,
                  kEglDepthSize, 24, kEglStencilSize, 8, kEglNone },
                { kEglSurfaceType, kEglPbufferBit, kEglRenderableType, kEglOpenglEs3Bit,
                  kEglRedSize, 8, kEglGreenSize, 8, kEglBlueSize, 8, kEglAlphaSize, 8,
                  kEglNone, kEglNone, kEglNone, kEglNone, kEglNone },
                { kEglSurfaceType, kEglPbufferBit, kEglRenderableType, kEglOpenglEs3Bit,
                  kEglNone, kEglNone, kEglNone, kEglNone, kEglNone, kEglNone, kEglNone,
                  kEglNone, kEglNone, kEglNone, kEglNone, kEglNone, kEglNone },
                { kEglSurfaceType, kEglPbufferBit, kEglRenderableType, kEglOpenglEs2Bit,
                  kEglRedSize, 8, kEglGreenSize, 8, kEglBlueSize, 8, kEglAlphaSize, 8,
                  kEglNone, kEglNone, kEglNone, kEglNone, kEglNone },
                { kEglSurfaceType, kEglPbufferBit, kEglRenderableType, kEglOpenglEs2Bit,
                  kEglNone, kEglNone, kEglNone, kEglNone, kEglNone, kEglNone, kEglNone,
                  kEglNone, kEglNone, kEglNone, kEglNone, kEglNone, kEglNone },
            };
            EGLConfig chosen = nullptr;
            EGLint ncfg = 0;
            for (const auto& attribs : cfgs) {
                if (eglChooseConfig(cand, attribs, &chosen, 1, &ncfg) && ncfg > 0) break;
            }
            if (ncfg <= 0 && !(is_surfaceless && no_cfg_ok)) return false;

            dpy = cand;
            cfg = (ncfg > 0) ? chosen : nullptr;
            surfaceless = is_surfaceless;
            return true;
        };

#ifdef _WIN32
        // ANGLE's D3D11 backend leaves the SDL window's WGL context alone.
        constexpr EGLenum kPlatformAngle = 0x3202;
        constexpr EGLint kTypeAngle = 0x3203, kD3D11Angle = 0x3208;
        const EGLint attrs[] = {kTypeAngle, kD3D11Angle, kEglNone};
        bool ok = eglGetPlatformDisplayEXT &&
                  try_display(eglGetPlatformDisplayEXT(kPlatformAngle, kEglDefaultDisplay, attrs));
#else
        auto get_plat_dpy = [&](EGLenum plat, void* native) -> EGLDisplay {
            if (eglGetPlatformDisplay) return eglGetPlatformDisplay(plat, native, nullptr);
            if (eglGetPlatformDisplayEXT) return eglGetPlatformDisplayEXT(plat, native, nullptr);
            return kEglNoDisplay;
        };

        // 1. Try surfaceless Mesa display
        bool ok = try_display(get_plat_dpy(kEglPlatformSurfacelessMesa, kEglDefaultDisplay));

        // 2. Enumerate all EGL devices across installed ICDs (EGL_EXT_device_enumeration)
        if (!ok && eglQueryDevicesEXT) {
            void* devs[16] = {};
            EGLint ndevs = 0;
            if (eglQueryDevicesEXT(16, devs, &ndevs) && ndevs > 0) {
                for (EGLint i = 0; i < ndevs && !ok; ++i) {
                    if (eglQueryDeviceStringEXT) {
                        const char* drm_file = eglQueryDeviceStringEXT(devs[i], kEglDrmDeviceFileExt);
                        if (drm_file && drm_file[0] == '/' && ::access(drm_file, R_OK | W_OK) != 0) {
                            continue;
                        }
                    }
                    ok = try_display(get_plat_dpy(kEglPlatformDeviceExt, devs[i]));
                }
            }
        }
#endif

        // Fall back to the default EGL display.
        if (!ok) {
            ok = try_display(eglGetDisplay(kEglDefaultDisplay));
        }
        if (!ok || dpy == kEglNoDisplay) {
            if (std::getenv("BRWSR_WEBGL_TRACE"))
                std::fprintf(stderr, "[webgl] No usable EGL display or configuration\n");
            return false;
        }

        if (!surfaceless && cfg && eglCreatePbufferSurface) {
            const EGLint pb_attribs[] = { kEglWidth, 1, kEglHeight, 1, kEglNone };
            pbuffer = eglCreatePbufferSurface(dpy, cfg, pb_attribs);
        }

        if (!surfaceless && !pbuffer) return false;

        // Load GLES 2.0 / 3.0 entry points
#define LOAD_GL(field, sym) assign_proc(gl.field, resolve_gl(sym))
        LOAD_GL(GetError, "glGetError");
        LOAD_GL(GetString, "glGetString");
        LOAD_GL(GetIntegerv, "glGetIntegerv");
        LOAD_GL(GetFloatv, "glGetFloatv");
        LOAD_GL(IsEnabled, "glIsEnabled");
        LOAD_GL(Viewport, "glViewport");
        LOAD_GL(Scissor, "glScissor");
        LOAD_GL(ClearColor, "glClearColor");
        LOAD_GL(ClearDepthf, "glClearDepthf");
        LOAD_GL(ClearStencil, "glClearStencil");
        LOAD_GL(Clear, "glClear");
        LOAD_GL(ClearBufferfv, "glClearBufferfv");
        LOAD_GL(ClearBufferiv, "glClearBufferiv");
        LOAD_GL(ClearBufferuiv, "glClearBufferuiv");
        LOAD_GL(ClearBufferfi, "glClearBufferfi");
        LOAD_GL(Enable, "glEnable");
        LOAD_GL(Disable, "glDisable");
        LOAD_GL(BlendFunc, "glBlendFunc");
        LOAD_GL(BlendFuncSeparate, "glBlendFuncSeparate");
        LOAD_GL(BlendEquation, "glBlendEquation");
        LOAD_GL(BlendEquationSeparate, "glBlendEquationSeparate");
        LOAD_GL(BlendColor, "glBlendColor");
        LOAD_GL(DepthFunc, "glDepthFunc");
        LOAD_GL(DepthMask, "glDepthMask");
        LOAD_GL(DepthRangef, "glDepthRangef");
        LOAD_GL(ColorMask, "glColorMask");
        LOAD_GL(CullFace, "glCullFace");
        LOAD_GL(FrontFace, "glFrontFace");
        LOAD_GL(LineWidth, "glLineWidth");
        LOAD_GL(PolygonOffset, "glPolygonOffset");
        LOAD_GL(StencilFunc, "glStencilFunc");
        LOAD_GL(StencilFuncSeparate, "glStencilFuncSeparate");
        LOAD_GL(StencilOp, "glStencilOp");
        LOAD_GL(StencilOpSeparate, "glStencilOpSeparate");
        LOAD_GL(StencilMask, "glStencilMask");
        LOAD_GL(StencilMaskSeparate, "glStencilMaskSeparate");
        LOAD_GL(SampleCoverage, "glSampleCoverage");
        LOAD_GL(Hint, "glHint");
        LOAD_GL(Flush, "glFlush");
        LOAD_GL(Finish, "glFinish");
        LOAD_GL(PixelStorei, "glPixelStorei");

        LOAD_GL(GenBuffers, "glGenBuffers");
        LOAD_GL(DeleteBuffers, "glDeleteBuffers");
        LOAD_GL(BindBuffer, "glBindBuffer");
        LOAD_GL(BufferData, "glBufferData");
        LOAD_GL(BufferSubData, "glBufferSubData");
        LOAD_GL(BindBufferBase, "glBindBufferBase");
        LOAD_GL(BindBufferRange, "glBindBufferRange");
        LOAD_GL(CopyBufferSubData, "glCopyBufferSubData");
        LOAD_GL(GenVertexArrays, "glGenVertexArrays");
        if (!gl.GenVertexArrays) LOAD_GL(GenVertexArrays, "glGenVertexArraysOES");
        LOAD_GL(DeleteVertexArrays, "glDeleteVertexArrays");
        if (!gl.DeleteVertexArrays) LOAD_GL(DeleteVertexArrays, "glDeleteVertexArraysOES");
        LOAD_GL(BindVertexArray, "glBindVertexArray");
        if (!gl.BindVertexArray) LOAD_GL(BindVertexArray, "glBindVertexArrayOES");

        LOAD_GL(CreateShader, "glCreateShader");
        LOAD_GL(DeleteShader, "glDeleteShader");
        LOAD_GL(ShaderSource, "glShaderSource");
        LOAD_GL(CompileShader, "glCompileShader");
        LOAD_GL(GetShaderiv, "glGetShaderiv");
        LOAD_GL(GetShaderInfoLog, "glGetShaderInfoLog");
        LOAD_GL(GetShaderPrecisionFormat, "glGetShaderPrecisionFormat");
        LOAD_GL(CreateProgram, "glCreateProgram");
        LOAD_GL(DeleteProgram, "glDeleteProgram");
        LOAD_GL(AttachShader, "glAttachShader");
        LOAD_GL(DetachShader, "glDetachShader");
        LOAD_GL(LinkProgram, "glLinkProgram");
        LOAD_GL(ValidateProgram, "glValidateProgram");
        LOAD_GL(UseProgram, "glUseProgram");
        LOAD_GL(GetProgramiv, "glGetProgramiv");
        LOAD_GL(GetProgramInfoLog, "glGetProgramInfoLog");
        LOAD_GL(BindAttribLocation, "glBindAttribLocation");
        LOAD_GL(GetAttribLocation, "glGetAttribLocation");
        LOAD_GL(GetUniformLocation, "glGetUniformLocation");
        LOAD_GL(GetActiveAttrib, "glGetActiveAttrib");
        LOAD_GL(GetActiveUniform, "glGetActiveUniform");
        LOAD_GL(GetUniformBlockIndex, "glGetUniformBlockIndex");
        LOAD_GL(UniformBlockBinding, "glUniformBlockBinding");
        LOAD_GL(GetActiveUniformBlockiv, "glGetActiveUniformBlockiv");

        LOAD_GL(EnableVertexAttribArray, "glEnableVertexAttribArray");
        LOAD_GL(DisableVertexAttribArray, "glDisableVertexAttribArray");
        LOAD_GL(VertexAttribPointer, "glVertexAttribPointer");
        LOAD_GL(VertexAttribIPointer, "glVertexAttribIPointer");
        LOAD_GL(VertexAttribDivisor, "glVertexAttribDivisor");
        if (!gl.VertexAttribDivisor) LOAD_GL(VertexAttribDivisor, "glVertexAttribDivisorEXT");
        LOAD_GL(VertexAttrib1f, "glVertexAttrib1f");
        LOAD_GL(VertexAttrib2f, "glVertexAttrib2f");
        LOAD_GL(VertexAttrib3f, "glVertexAttrib3f");
        LOAD_GL(VertexAttrib4f, "glVertexAttrib4f");

        LOAD_GL(Uniform1f, "glUniform1f");
        LOAD_GL(Uniform2f, "glUniform2f");
        LOAD_GL(Uniform3f, "glUniform3f");
        LOAD_GL(Uniform4f, "glUniform4f");
        LOAD_GL(Uniform1fv, "glUniform1fv");
        LOAD_GL(Uniform2fv, "glUniform2fv");
        LOAD_GL(Uniform3fv, "glUniform3fv");
        LOAD_GL(Uniform4fv, "glUniform4fv");
        LOAD_GL(Uniform1i, "glUniform1i");
        LOAD_GL(Uniform2i, "glUniform2i");
        LOAD_GL(Uniform3i, "glUniform3i");
        LOAD_GL(Uniform4i, "glUniform4i");
        LOAD_GL(Uniform1iv, "glUniform1iv");
        LOAD_GL(Uniform2iv, "glUniform2iv");
        LOAD_GL(Uniform3iv, "glUniform3iv");
        LOAD_GL(Uniform4iv, "glUniform4iv");
        LOAD_GL(Uniform1uiv, "glUniform1uiv");
        LOAD_GL(Uniform2uiv, "glUniform2uiv");
        LOAD_GL(Uniform3uiv, "glUniform3uiv");
        LOAD_GL(Uniform4uiv, "glUniform4uiv");
        LOAD_GL(UniformMatrix2fv, "glUniformMatrix2fv");
        LOAD_GL(UniformMatrix3fv, "glUniformMatrix3fv");
        LOAD_GL(UniformMatrix4fv, "glUniformMatrix4fv");
        LOAD_GL(UniformMatrix2x3fv, "glUniformMatrix2x3fv");
        LOAD_GL(UniformMatrix3x2fv, "glUniformMatrix3x2fv");
        LOAD_GL(UniformMatrix2x4fv, "glUniformMatrix2x4fv");
        LOAD_GL(UniformMatrix4x2fv, "glUniformMatrix4x2fv");
        LOAD_GL(UniformMatrix3x4fv, "glUniformMatrix3x4fv");
        LOAD_GL(UniformMatrix4x3fv, "glUniformMatrix4x3fv");

        LOAD_GL(GenTextures, "glGenTextures");
        LOAD_GL(DeleteTextures, "glDeleteTextures");
        LOAD_GL(BindTexture, "glBindTexture");
        LOAD_GL(ActiveTexture, "glActiveTexture");
        LOAD_GL(TexImage2D, "glTexImage2D");
        LOAD_GL(TexSubImage2D, "glTexSubImage2D");
        LOAD_GL(TexStorage2D, "glTexStorage2D");
        LOAD_GL(TexStorage3D, "glTexStorage3D");
        LOAD_GL(TexImage3D, "glTexImage3D");
        LOAD_GL(TexSubImage3D, "glTexSubImage3D");
        LOAD_GL(CompressedTexImage2D, "glCompressedTexImage2D");
        LOAD_GL(CopyTexImage2D, "glCopyTexImage2D");
        LOAD_GL(CopyTexSubImage2D, "glCopyTexSubImage2D");
        LOAD_GL(TexParameteri, "glTexParameteri");
        LOAD_GL(TexParameterf, "glTexParameterf");
        LOAD_GL(GenerateMipmap, "glGenerateMipmap");
        LOAD_GL(GenSamplers, "glGenSamplers");
        LOAD_GL(DeleteSamplers, "glDeleteSamplers");
        LOAD_GL(BindSampler, "glBindSampler");
        LOAD_GL(SamplerParameteri, "glSamplerParameteri");
        LOAD_GL(SamplerParameterf, "glSamplerParameterf");

        LOAD_GL(GenFramebuffers, "glGenFramebuffers");
        LOAD_GL(DeleteFramebuffers, "glDeleteFramebuffers");
        LOAD_GL(BindFramebuffer, "glBindFramebuffer");
        LOAD_GL(FramebufferTexture2D, "glFramebufferTexture2D");
        LOAD_GL(FramebufferTextureLayer, "glFramebufferTextureLayer");
        LOAD_GL(FramebufferRenderbuffer, "glFramebufferRenderbuffer");
        LOAD_GL(CheckFramebufferStatus, "glCheckFramebufferStatus");
        LOAD_GL(BlitFramebuffer, "glBlitFramebuffer");
        LOAD_GL(DrawBuffers, "glDrawBuffers");
        LOAD_GL(ReadBuffer, "glReadBuffer");
        LOAD_GL(InvalidateFramebuffer, "glInvalidateFramebuffer");
        LOAD_GL(GenRenderbuffers, "glGenRenderbuffers");
        LOAD_GL(DeleteRenderbuffers, "glDeleteRenderbuffers");
        LOAD_GL(BindRenderbuffer, "glBindRenderbuffer");
        LOAD_GL(RenderbufferStorage, "glRenderbufferStorage");
        LOAD_GL(RenderbufferStorageMultisample, "glRenderbufferStorageMultisample");

        LOAD_GL(DrawArrays, "glDrawArrays");
        LOAD_GL(DrawElements, "glDrawElements");
        LOAD_GL(DrawArraysInstanced, "glDrawArraysInstanced");
        if (!gl.DrawArraysInstanced) LOAD_GL(DrawArraysInstanced, "glDrawArraysInstancedEXT");
        LOAD_GL(DrawElementsInstanced, "glDrawElementsInstanced");
        if (!gl.DrawElementsInstanced) LOAD_GL(DrawElementsInstanced, "glDrawElementsInstancedEXT");
        LOAD_GL(DrawRangeElements, "glDrawRangeElements");
        LOAD_GL(ReadPixels, "glReadPixels");

        LOAD_GL(GenQueries, "glGenQueries");
        LOAD_GL(DeleteQueries, "glDeleteQueries");
        LOAD_GL(BeginQuery, "glBeginQuery");
        LOAD_GL(EndQuery, "glEndQuery");
        LOAD_GL(GetQueryObjectuiv, "glGetQueryObjectuiv");
        LOAD_GL(FenceSync, "glFenceSync");
        LOAD_GL(DeleteSync, "glDeleteSync");
        LOAD_GL(ClientWaitSync, "glClientWaitSync");
        LOAD_GL(GetSynciv, "glGetSynciv");
#undef LOAD_GL

        if (!gl.CreateShader || !gl.GenFramebuffers || !gl.ReadPixels || !gl.DrawArrays) {
            return false;
        }
        ready = true;
        return true;
    }
};

pthread_mutex_t g_egl_mutex = PTHREAD_MUTEX_INITIALIZER;
EglRuntime g_egl;

#else
// ============================================================================
// Backend B: krnl Native Hardware-Accelerated OpenGL 3.3+/4.3
// ============================================================================

inline GlApi make_krnl_gl_api() {
    GlApi g;
    g.GetError = ::glGetError;
    g.GetString = ::glGetString;
    g.GetIntegerv = ::glGetIntegerv;
    g.GetFloatv = ::glGetFloatv;
    g.IsEnabled = ::glIsEnabled;
    g.Viewport = ::glViewport;
    g.Scissor = ::glScissor;
    g.ClearColor = ::glClearColor;
    g.ClearDepthf = ::glClearDepthf;
    g.ClearStencil = ::glClearStencil;
    g.Clear = ::glClear;
    g.ClearBufferfv = ::glClearBufferfv;
    g.ClearBufferiv = ::glClearBufferiv;
    g.ClearBufferuiv = ::glClearBufferuiv;
    g.ClearBufferfi = ::glClearBufferfi;
    g.Enable = ::glEnable;
    g.Disable = ::glDisable;
    g.BlendFunc = ::glBlendFunc;
    g.BlendFuncSeparate = ::glBlendFuncSeparate;
    g.BlendEquation = ::glBlendEquation;
    g.BlendEquationSeparate = ::glBlendEquationSeparate;
    g.BlendColor = ::glBlendColor;
    g.DepthFunc = ::glDepthFunc;
    g.DepthMask = ::glDepthMask;
    g.DepthRangef = ::glDepthRangef;
    g.ColorMask = ::glColorMask;
    g.CullFace = ::glCullFace;
    g.FrontFace = ::glFrontFace;
    g.LineWidth = ::glLineWidth;
    g.PolygonOffset = ::glPolygonOffset;
    g.StencilFunc = ::glStencilFunc;
    g.StencilFuncSeparate = ::glStencilFuncSeparate;
    g.StencilOp = ::glStencilOp;
    g.StencilOpSeparate = ::glStencilOpSeparate;
    g.StencilMask = ::glStencilMask;
    g.StencilMaskSeparate = ::glStencilMaskSeparate;
    g.SampleCoverage = ::glSampleCoverage;
    g.Hint = ::glHint;
    g.Flush = ::glFlush;
    g.Finish = ::glFinish;
    g.PixelStorei = ::glPixelStorei;

    g.GenBuffers = ::glGenBuffers;
    g.DeleteBuffers = ::glDeleteBuffers;
    g.BindBuffer = ::glBindBuffer;
    g.BufferData = ::glBufferData;
    g.BufferSubData = ::glBufferSubData;
    g.BindBufferBase = ::glBindBufferBase;
    g.BindBufferRange = ::glBindBufferRange;
    g.CopyBufferSubData = ::glCopyBufferSubData;
    g.GenVertexArrays = ::glGenVertexArrays;
    g.DeleteVertexArrays = ::glDeleteVertexArrays;
    g.BindVertexArray = ::glBindVertexArray;

    g.CreateShader = ::glCreateShader;
    g.DeleteShader = ::glDeleteShader;
    g.ShaderSource = ::glShaderSource;
    g.CompileShader = ::glCompileShader;
    g.GetShaderiv = ::glGetShaderiv;
    g.GetShaderInfoLog = ::glGetShaderInfoLog;
    g.GetShaderPrecisionFormat = ::glGetShaderPrecisionFormat;
    g.CreateProgram = ::glCreateProgram;
    g.DeleteProgram = ::glDeleteProgram;
    g.AttachShader = ::glAttachShader;
    g.DetachShader = ::glDetachShader;
    g.LinkProgram = ::glLinkProgram;
    g.ValidateProgram = ::glValidateProgram;
    g.UseProgram = ::glUseProgram;
    g.GetProgramiv = ::glGetProgramiv;
    g.GetProgramInfoLog = ::glGetProgramInfoLog;
    g.BindAttribLocation = ::glBindAttribLocation;
    g.GetAttribLocation = ::glGetAttribLocation;
    g.GetUniformLocation = ::glGetUniformLocation;
    g.GetActiveAttrib = ::glGetActiveAttrib;
    g.GetActiveUniform = ::glGetActiveUniform;
    g.GetUniformBlockIndex = ::glGetUniformBlockIndex;
    g.UniformBlockBinding = ::glUniformBlockBinding;
    g.GetActiveUniformBlockiv = ::glGetActiveUniformBlockiv;

    g.EnableVertexAttribArray = ::glEnableVertexAttribArray;
    g.DisableVertexAttribArray = ::glDisableVertexAttribArray;
    g.VertexAttribPointer = ::glVertexAttribPointer;
    g.VertexAttribIPointer = ::glVertexAttribIPointer;
    g.VertexAttribDivisor = ::glVertexAttribDivisor;
    g.VertexAttrib1f = ::glVertexAttrib1f;
    g.VertexAttrib2f = ::glVertexAttrib2f;
    g.VertexAttrib3f = ::glVertexAttrib3f;
    g.VertexAttrib4f = ::glVertexAttrib4f;

    g.Uniform1f = ::glUniform1f;
    g.Uniform2f = ::glUniform2f;
    g.Uniform3f = ::glUniform3f;
    g.Uniform4f = ::glUniform4f;
    g.Uniform1fv = ::glUniform1fv;
    g.Uniform2fv = ::glUniform2fv;
    g.Uniform3fv = ::glUniform3fv;
    g.Uniform4fv = ::glUniform4fv;
    g.Uniform1i = ::glUniform1i;
    g.Uniform2i = ::glUniform2i;
    g.Uniform3i = ::glUniform3i;
    g.Uniform4i = ::glUniform4i;
    g.Uniform1iv = ::glUniform1iv;
    g.Uniform2iv = ::glUniform2iv;
    g.Uniform3iv = ::glUniform3iv;
    g.Uniform4iv = ::glUniform4iv;
    g.Uniform1uiv = ::glUniform1uiv;
    g.Uniform2uiv = ::glUniform2uiv;
    g.Uniform3uiv = ::glUniform3uiv;
    g.Uniform4uiv = ::glUniform4uiv;
    g.UniformMatrix2fv = ::glUniformMatrix2fv;
    g.UniformMatrix3fv = ::glUniformMatrix3fv;
    g.UniformMatrix4fv = ::glUniformMatrix4fv;
    g.UniformMatrix2x3fv = ::glUniformMatrix2x3fv;
    g.UniformMatrix3x2fv = ::glUniformMatrix3x2fv;
    g.UniformMatrix2x4fv = ::glUniformMatrix2x4fv;
    g.UniformMatrix4x2fv = ::glUniformMatrix4x2fv;
    g.UniformMatrix3x4fv = ::glUniformMatrix3x4fv;
    g.UniformMatrix4x3fv = ::glUniformMatrix4x3fv;

    g.GenTextures = ::glGenTextures;
    g.DeleteTextures = ::glDeleteTextures;
    g.BindTexture = ::glBindTexture;
    g.ActiveTexture = ::glActiveTexture;
    g.TexImage2D = ::glTexImage2D;
    g.TexSubImage2D = ::glTexSubImage2D;
    g.TexStorage2D = ::glTexStorage2D;
    g.TexStorage3D = ::glTexStorage3D;
    g.TexImage3D = ::glTexImage3D;
    g.TexSubImage3D = ::glTexSubImage3D;
    g.CompressedTexImage2D = ::glCompressedTexImage2D;
    g.CopyTexImage2D = ::glCopyTexImage2D;
    g.CopyTexSubImage2D = ::glCopyTexSubImage2D;
    g.TexParameteri = ::glTexParameteri;
    g.TexParameterf = ::glTexParameterf;
    g.GenerateMipmap = ::glGenerateMipmap;
    g.GenSamplers = ::glGenSamplers;
    g.DeleteSamplers = ::glDeleteSamplers;
    g.BindSampler = ::glBindSampler;
    g.SamplerParameteri = ::glSamplerParameteri;
    g.SamplerParameterf = ::glSamplerParameterf;

    g.GenFramebuffers = ::glGenFramebuffers;
    g.DeleteFramebuffers = ::glDeleteFramebuffers;
    g.BindFramebuffer = ::glBindFramebuffer;
    g.FramebufferTexture2D = ::glFramebufferTexture2D;
    g.FramebufferTextureLayer = ::glFramebufferTextureLayer;
    g.FramebufferRenderbuffer = ::glFramebufferRenderbuffer;
    g.CheckFramebufferStatus = ::glCheckFramebufferStatus;
    g.BlitFramebuffer = ::glBlitFramebuffer;
    g.DrawBuffers = ::glDrawBuffers;
    g.ReadBuffer = ::glReadBuffer;
    g.InvalidateFramebuffer = ::glInvalidateFramebuffer;
    g.GenRenderbuffers = ::glGenRenderbuffers;
    g.DeleteRenderbuffers = ::glDeleteRenderbuffers;
    g.BindRenderbuffer = ::glBindRenderbuffer;
    g.RenderbufferStorage = ::glRenderbufferStorage;
    g.RenderbufferStorageMultisample = ::glRenderbufferStorageMultisample;

    g.DrawArrays = ::glDrawArrays;
    g.DrawElements = ::glDrawElements;
    g.DrawArraysInstanced = ::glDrawArraysInstanced;
    g.DrawElementsInstanced = ::glDrawElementsInstanced;
    g.DrawRangeElements = ::glDrawRangeElements;
    g.ReadPixels = ::glReadPixels;

    g.GenQueries = ::glGenQueries;
    g.DeleteQueries = ::glDeleteQueries;
    g.BeginQuery = ::glBeginQuery;
    g.EndQuery = ::glEndQuery;
    g.GetQueryObjectuiv = ::glGetQueryObjectuiv;
    g.FenceSync = ::glFenceSync;
    g.DeleteSync = ::glDeleteSync;
    g.ClientWaitSync = ::glClientWaitSync;
    g.GetSynciv = ::glGetSynciv;
    return g;
}
#endif // !BRWSR_KRNL

#endif // BRWSR_HAS_GL || BRWSR_KRNL

} // namespace

// ============================================================================
// WebGLContext::HwState & RAII Scope Guard
// ============================================================================

struct WebGLContext::HwState {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    GlApi gl;
    bool has_es3 = false;
    bool translate_to_desktop330 = false;

#if !defined(BRWSR_KRNL)
    EGLDisplay egl_dpy = kEglNoDisplay;
    EGLSurface egl_surf = kEglNoSurface;
    EGLContext egl_ctx = kEglNoContext;
#endif

    // Default offscreen FBO (represents WebGL default drawing buffer 0)
    GLuint default_fbo = 0;
    GLuint default_color_tex = 0;
    GLuint default_ds_rb = 0;
    GLuint default_stencil_rb = 0;
    GLuint default_vao = 0; // Required for Desktop GL 3.3 core when WebGL VAO 0 is bound
    std::vector<uint8_t> readback_scratch; // Reusable readback buffer (avoids per-frame alloc)

    // Tracked raw GL bindings (for krnl state save/restore & default FBO mapping)
    GLuint cur_draw_fbo = 0;
    GLuint cur_read_fbo = 0;
    GLuint cur_program = 0;
    GLuint cur_vao = 0;
    GLuint cur_array_buf = 0;
    GLuint cur_elem_buf = 0;
    GLuint cur_tex2d_unit0 = 0;
    GLuint active_tex_unit = 0;
    GLint vp[4] = {0, 0, 300, 150};
    GLint sc[4] = {0, 0, 300, 150};
    GLenum cur_read_buf = kGlColorAttachment0;

    // Per-VAO enabled vertex attribute bindings (validated before HW glDraw*)
    struct HwAttribState {
        bool enabled = false;
        uint32_t buffer_id = 0;
        int size = 4;
        uint32_t type = kGlFloat;
        int stride = 0;
        int offset = 0;
        uint32_t divisor = 0;
    };

    // Handle tables (WebGL uint32_t handle -> real GL object ID)
    std::unordered_map<uint32_t, GLuint> buffers;
    std::unordered_map<uint32_t, size_t> buffer_sizes;
    std::unordered_map<uint32_t, uint32_t> vao_elem_buf;
    std::unordered_map<uint32_t, std::unordered_map<uint32_t, HwAttribState>> vao_attribs;
    std::unordered_map<uint32_t, uint32_t> bound_target_buf;
    std::unordered_map<uint32_t, GLuint> shaders;
    std::unordered_map<uint32_t, uint32_t> shader_types;
    std::unordered_map<uint32_t, GLuint> programs;
    std::unordered_map<uint32_t, GLuint> textures;
    std::unordered_map<uint32_t, GLuint> vaos;
    std::unordered_map<uint32_t, GLuint> fbos;
    std::unordered_map<uint32_t, GLuint> rbos;
    std::unordered_map<uint32_t, GLuint> samplers;
    std::unordered_map<uint32_t, GLuint> queries;
    std::unordered_map<uint32_t, GlSyncT> syncs;

    GLuint lookup(const std::unordered_map<uint32_t, GLuint>& m, uint32_t h) const {
        if (h == 0) return 0;
        auto it = m.find(h);
        return (it != m.end()) ? it->second : 0;
    }

    GLuint resolve_fbo(uint32_t h) const {
        if (h == 0) return default_fbo;
        return lookup(fbos, h);
    }

    GLuint resolve_vao(uint32_t h) const {
        if (h == 0) return default_vao;
        return lookup(vaos, h);
    }

    static uint64_t attrib_elem_bytes(int size, uint32_t type) {
        if (size < 1 || size > 4) return 0ULL;
        if (type == kGlUnsignedInt2101010Rev || type == kGlInt2101010Rev) {
            return (size == 4) ? 4ULL : 0ULL;
        }
        uint64_t comp_sz = 0ULL;
        switch (type) {
        case kGlByte:
        case kGlUnsignedByte:
            comp_sz = 1ULL;
            break;
        case kGlShort:
        case kGlUnsignedShort:
        case kGlHalfFloat:
        case kGlHalfFloatOes:
            comp_sz = 2ULL;
            break;
        case kGlInt:
        case kGlUnsignedInt:
        case kGlFloat:
        case kGlFixed:
            comp_sz = 4ULL;
            break;
        default:
            return 0ULL;
        }
        return static_cast<uint64_t>(size) * comp_sz;
    }

    bool validate_draw_attribs(uint32_t bound_vao, uint64_t max_vertex_index, uint64_t instance_count) const {
        auto vit = vao_attribs.find(bound_vao);
        if (vit == vao_attribs.end()) return true;
        for (const auto& kv : vit->second) {
            const auto& a = kv.second;
            if (!a.enabled) continue;
            if (a.buffer_id == 0) return false;
            auto sit = buffer_sizes.find(a.buffer_id);
            if (sit == buffer_sizes.end() || sit->second == 0) return false;
            const uint64_t buf_sz = static_cast<uint64_t>(sit->second);
            const uint64_t elem_bytes = attrib_elem_bytes(a.size, a.type);
            if (elem_bytes == 0ULL || a.offset < 0 || a.stride < 0) return false;
            const uint64_t stride = (a.stride > 0) ? static_cast<uint64_t>(a.stride) : elem_bytes;
            const uint64_t idx = (a.divisor == 0u)
                ? max_vertex_index
                : ((instance_count > 0ULL) ? ((instance_count - 1ULL) / static_cast<uint64_t>(a.divisor)) : 0ULL);
            const uint64_t off64 = static_cast<uint64_t>(a.offset);
            if (off64 > buf_sz || elem_bytes > buf_sz - off64) return false;
            const uint64_t avail_for_steps = buf_sz - off64 - elem_bytes;
            if (stride > 0ULL && idx > avail_for_steps / stride) return false;
        }
        return true;
    }

#if !defined(BRWSR_KRNL)
    bool       batch_active = false;
    bool       batch_restore_egl = false;
    bool       batch_restore_glx = false;
    EGLDisplay batch_prev_dpy = kEglNoDisplay;
    EGLSurface batch_prev_draw = kEglNoSurface;
    EGLSurface batch_prev_read = kEglNoSurface;
    EGLContext batch_prev_ctx = kEglNoContext;
    void*      batch_prev_glx_dpy = nullptr;
    uintptr_t  batch_prev_glx_draw = 0;
    uintptr_t  batch_prev_glx_read = 0;
    void*      batch_prev_glx_ctx = nullptr;

    void enter_batch(const WebGLContext*) {
        if (batch_active || !egl_ctx) return;
        pthread_mutex_lock(&g_egl_mutex);
        batch_restore_egl = false;
        batch_restore_glx = false;
        batch_prev_dpy = g_egl.eglGetCurrentDisplay ? g_egl.eglGetCurrentDisplay() : kEglNoDisplay;
        batch_prev_ctx = g_egl.eglGetCurrentContext ? g_egl.eglGetCurrentContext() : kEglNoContext;
        if (batch_prev_ctx == egl_ctx && batch_prev_dpy == egl_dpy) {
            batch_active = true;
            return;
        }
        if (batch_prev_ctx != kEglNoContext && batch_prev_dpy != kEglNoDisplay) {
            batch_prev_draw = g_egl.eglGetCurrentSurface ? g_egl.eglGetCurrentSurface(kEglDraw) : kEglNoSurface;
            batch_prev_read = g_egl.eglGetCurrentSurface ? g_egl.eglGetCurrentSurface(kEglRead) : kEglNoSurface;
            batch_restore_egl = true;
        } else if (g_egl.glXGetCurrentContext && g_egl.glXMakeContextCurrent) {
            batch_prev_glx_ctx = g_egl.glXGetCurrentContext();
            if (batch_prev_glx_ctx) {
                batch_prev_glx_dpy = g_egl.glXGetCurrentDisplay ? g_egl.glXGetCurrentDisplay() : nullptr;
                batch_prev_glx_draw = g_egl.glXGetCurrentDrawable ? g_egl.glXGetCurrentDrawable() : 0;
                batch_prev_glx_read = g_egl.glXGetCurrentReadDrawable ? g_egl.glXGetCurrentReadDrawable() : batch_prev_glx_draw;
                batch_restore_glx = (batch_prev_glx_dpy != nullptr);
            }
        }
        if (g_egl.eglMakeCurrent(egl_dpy, egl_surf, egl_surf, egl_ctx)) {
            batch_active = true;
        } else {
            pthread_mutex_unlock(&g_egl_mutex);
        }
    }

    void leave_batch() {
        if (!batch_active) return;
        batch_active = false;
        if (batch_restore_egl) {
            g_egl.eglMakeCurrent(batch_prev_dpy, batch_prev_draw, batch_prev_read, batch_prev_ctx);
        } else if (batch_restore_glx) {
            g_egl.eglMakeCurrent(egl_dpy, kEglNoSurface, kEglNoSurface, kEglNoContext);
            g_egl.glXMakeContextCurrent(batch_prev_glx_dpy, batch_prev_glx_draw, batch_prev_glx_read, batch_prev_glx_ctx);
        }
        pthread_mutex_unlock(&g_egl_mutex);
    }

    struct Scope {
        bool active = false;
        bool borrowed = false;
        bool restore_egl = false;
        bool restore_glx = false;
        EGLDisplay prev_dpy = kEglNoDisplay;
        EGLSurface prev_draw = kEglNoSurface;
        EGLSurface prev_read = kEglNoSurface;
        EGLContext prev_ctx = kEglNoContext;
        void* prev_glx_dpy = nullptr;
        uintptr_t prev_glx_draw = 0;
        uintptr_t prev_glx_read = 0;
        void* prev_glx_ctx = nullptr;
        EGLDisplay my_dpy = kEglNoDisplay;

        Scope(const WebGLContext* ctx, HwState* hw) {
            (void)ctx;
            if (!hw || !hw->egl_ctx) return;
            if (hw->batch_active) {
                active = true;
                borrowed = true;
                return;
            }
            pthread_mutex_lock(&g_egl_mutex);
            my_dpy = hw->egl_dpy;
            prev_dpy = g_egl.eglGetCurrentDisplay ? g_egl.eglGetCurrentDisplay() : kEglNoDisplay;
            prev_ctx = g_egl.eglGetCurrentContext ? g_egl.eglGetCurrentContext() : kEglNoContext;
            if (prev_ctx == hw->egl_ctx && prev_dpy == hw->egl_dpy) {
                active = true;
                return;
            }
            if (prev_ctx != kEglNoContext && prev_dpy != kEglNoDisplay) {
                prev_draw = g_egl.eglGetCurrentSurface ? g_egl.eglGetCurrentSurface(kEglDraw) : kEglNoSurface;
                prev_read = g_egl.eglGetCurrentSurface ? g_egl.eglGetCurrentSurface(kEglRead) : kEglNoSurface;
                restore_egl = true;
            } else if (g_egl.glXGetCurrentContext && g_egl.glXMakeContextCurrent) {
                prev_glx_ctx = g_egl.glXGetCurrentContext();
                if (prev_glx_ctx) {
                    prev_glx_dpy = g_egl.glXGetCurrentDisplay ? g_egl.glXGetCurrentDisplay() : nullptr;
                    prev_glx_draw = g_egl.glXGetCurrentDrawable ? g_egl.glXGetCurrentDrawable() : 0;
                    prev_glx_read = g_egl.glXGetCurrentReadDrawable ? g_egl.glXGetCurrentReadDrawable() : prev_glx_draw;
                    restore_glx = (prev_glx_dpy != nullptr);
                }
            }
            if (g_egl.eglMakeCurrent(hw->egl_dpy, hw->egl_surf, hw->egl_surf, hw->egl_ctx)) {
                active = true;
            } else {
                pthread_mutex_unlock(&g_egl_mutex);
            }
        }

        ~Scope() {
            if (!active || borrowed) return;
            if (restore_egl) {
                g_egl.eglMakeCurrent(prev_dpy, prev_draw, prev_read, prev_ctx);
            } else if (restore_glx) {
                g_egl.eglMakeCurrent(my_dpy, kEglNoSurface, kEglNoSurface, kEglNoContext);
                g_egl.glXMakeContextCurrent(prev_glx_dpy, prev_glx_draw, prev_glx_read, prev_glx_ctx);
            }
            pthread_mutex_unlock(&g_egl_mutex);
        }
    };
#else
    bool      batch_active = false;
    GLint     batch_saved_draw_fbo = 0;
    GLint     batch_saved_read_fbo = 0;
    GLint     batch_saved_vp[4] = {0, 0, 0, 0};
    GLint     batch_saved_sc[4] = {0, 0, 0, 0};
    GLint     batch_saved_prog = 0;
    GLint     batch_saved_vao = 0;
    GLint     batch_saved_abuf = 0;
    GLint     batch_saved_ebuf = 0;
    GLint     batch_saved_act_tex = 0;
    GLint     batch_saved_tex2d = 0;
    GLboolean batch_saved_scissor = 0;
    GLboolean batch_saved_blend = 0;
    GLboolean batch_saved_depth = 0;
    GLboolean batch_saved_stencil = 0;
    GLboolean batch_saved_cull = 0;

    void enter_batch(const WebGLContext* ctx) {
        if (batch_active || !ctx) return;
        ::glGetIntegerv(kGlFramebufferBinding, &batch_saved_draw_fbo);
        ::glGetIntegerv(kGlReadFramebufferBind, &batch_saved_read_fbo);
        ::glGetIntegerv(kGlViewport, batch_saved_vp);
        ::glGetIntegerv(kGlScissorBox, batch_saved_sc);
        ::glGetIntegerv(kGlCurrentProgram, &batch_saved_prog);
        ::glGetIntegerv(kGlVertexArrayBinding, &batch_saved_vao);
        ::glGetIntegerv(kGlArrayBufferBinding, &batch_saved_abuf);
        ::glGetIntegerv(kGlElemArrayBufBinding, &batch_saved_ebuf);
        ::glGetIntegerv(kGlActiveTexture, &batch_saved_act_tex);
        ::glGetIntegerv(kGlTextureBinding2D, &batch_saved_tex2d);
        batch_saved_scissor = ::glIsEnabled(kGlScissorTest);
        batch_saved_blend = ::glIsEnabled(kGlBlend);
        batch_saved_depth = ::glIsEnabled(kGlDepthTest);
        batch_saved_stencil = ::glIsEnabled(kGlStencilTest);
        batch_saved_cull = ::glIsEnabled(kGlCullFace);

        ::glBindFramebuffer(kGlDrawFramebuffer, cur_draw_fbo ? cur_draw_fbo : default_fbo);
        ::glBindFramebuffer(kGlReadFramebuffer, cur_read_fbo ? cur_read_fbo : default_fbo);
        ::glViewport(vp[0], vp[1], vp[2], vp[3]);
        ::glScissor(sc[0], sc[1], sc[2], sc[3]);
        ::glUseProgram(cur_program);
        ::glBindVertexArray(cur_vao ? cur_vao : default_vao);
        ::glBindBuffer(kGlArrayBuffer, cur_array_buf);
        ::glActiveTexture(kGlTexture0);
        ::glBindTexture(kGlTexture2D, cur_tex2d_unit0);
        if (active_tex_unit != 0) {
            ::glActiveTexture(kGlTexture0 + active_tex_unit);
        }
        auto set_cap = [](GLenum cap, bool en) {
            if (en) ::glEnable(cap);
            else ::glDisable(cap);
        };
        set_cap(kGlScissorTest, ctx->is_enabled(kGlScissorTest));
        set_cap(kGlBlend, ctx->is_enabled(kGlBlend));
        set_cap(kGlDepthTest, ctx->is_enabled(kGlDepthTest));
        set_cap(kGlStencilTest, ctx->is_enabled(kGlStencilTest));
        set_cap(kGlCullFace, ctx->is_enabled(kGlCullFace));
        batch_active = true;
    }

    void leave_batch() {
        if (!batch_active) return;
        batch_active = false;
        ::glBindVertexArray(static_cast<GLuint>(batch_saved_vao));
        ::glBindBuffer(kGlArrayBuffer, static_cast<GLuint>(batch_saved_abuf));
        ::glBindBuffer(kGlElemArrayBuf, static_cast<GLuint>(batch_saved_ebuf));
        ::glUseProgram(static_cast<GLuint>(batch_saved_prog));
        ::glActiveTexture(static_cast<GLenum>(batch_saved_act_tex));
        ::glBindTexture(kGlTexture2D, static_cast<GLuint>(batch_saved_tex2d));
        ::glBindFramebuffer(kGlDrawFramebuffer, static_cast<GLuint>(batch_saved_draw_fbo));
        ::glBindFramebuffer(kGlReadFramebuffer, static_cast<GLuint>(batch_saved_read_fbo));
        ::glViewport(batch_saved_vp[0], batch_saved_vp[1], batch_saved_vp[2], batch_saved_vp[3]);
        ::glScissor(batch_saved_sc[0], batch_saved_sc[1], batch_saved_sc[2], batch_saved_sc[3]);
        auto restore_cap = [](GLenum cap, GLboolean en) {
            if (en) ::glEnable(cap);
            else ::glDisable(cap);
        };
        restore_cap(kGlScissorTest, batch_saved_scissor);
        restore_cap(kGlBlend, batch_saved_blend);
        restore_cap(kGlDepthTest, batch_saved_depth);
        restore_cap(kGlStencilTest, batch_saved_stencil);
        restore_cap(kGlCullFace, batch_saved_cull);
    }

    struct Scope {
        bool active = false;
        bool borrowed = false;
        GLint saved_draw_fbo = 0;
        GLint saved_read_fbo = 0;
        GLint saved_vp[4] = {0, 0, 0, 0};
        GLint saved_sc[4] = {0, 0, 0, 0};
        GLint saved_prog = 0;
        GLint saved_vao = 0;
        GLint saved_abuf = 0;
        GLint saved_ebuf = 0;
        GLint saved_act_tex = 0;
        GLint saved_tex2d = 0;
        GLboolean saved_scissor = 0;
        GLboolean saved_blend = 0;
        GLboolean saved_depth = 0;
        GLboolean saved_stencil = 0;
        GLboolean saved_cull = 0;

        Scope(const WebGLContext* ctx, HwState* hw) {
            if (!ctx || !hw) return;
            if (hw->batch_active) {
                active = true;
                borrowed = true;
                return;
            }
            ::glGetIntegerv(kGlFramebufferBinding, &saved_draw_fbo);
            ::glGetIntegerv(kGlReadFramebufferBind, &saved_read_fbo);
            ::glGetIntegerv(kGlViewport, saved_vp);
            ::glGetIntegerv(kGlScissorBox, saved_sc);
            ::glGetIntegerv(kGlCurrentProgram, &saved_prog);
            ::glGetIntegerv(kGlVertexArrayBinding, &saved_vao);
            ::glGetIntegerv(kGlArrayBufferBinding, &saved_abuf);
            ::glGetIntegerv(kGlElemArrayBufBinding, &saved_ebuf);
            ::glGetIntegerv(kGlActiveTexture, &saved_act_tex);
            ::glGetIntegerv(kGlTextureBinding2D, &saved_tex2d);
            saved_scissor = ::glIsEnabled(kGlScissorTest);
            saved_blend = ::glIsEnabled(kGlBlend);
            saved_depth = ::glIsEnabled(kGlDepthTest);
            saved_stencil = ::glIsEnabled(kGlStencilTest);
            saved_cull = ::glIsEnabled(kGlCullFace);

            ::glBindFramebuffer(kGlDrawFramebuffer, hw->cur_draw_fbo ? hw->cur_draw_fbo : hw->default_fbo);
            ::glBindFramebuffer(kGlReadFramebuffer, hw->cur_read_fbo ? hw->cur_read_fbo : hw->default_fbo);
            ::glViewport(hw->vp[0], hw->vp[1], hw->vp[2], hw->vp[3]);
            ::glScissor(hw->sc[0], hw->sc[1], hw->sc[2], hw->sc[3]);
            ::glUseProgram(hw->cur_program);
            ::glBindVertexArray(hw->cur_vao ? hw->cur_vao : hw->default_vao);
            ::glBindBuffer(kGlArrayBuffer, hw->cur_array_buf);
            ::glActiveTexture(kGlTexture0);
            ::glBindTexture(kGlTexture2D, hw->cur_tex2d_unit0);
            if (hw->active_tex_unit != 0) {
                ::glActiveTexture(kGlTexture0 + hw->active_tex_unit);
            }
            auto set_cap = [](GLenum cap, bool en) {
                if (en) ::glEnable(cap);
                else ::glDisable(cap);
            };
            set_cap(kGlScissorTest, ctx->is_enabled(kGlScissorTest));
            set_cap(kGlBlend, ctx->is_enabled(kGlBlend));
            set_cap(kGlDepthTest, ctx->is_enabled(kGlDepthTest));
            set_cap(kGlStencilTest, ctx->is_enabled(kGlStencilTest));
            set_cap(kGlCullFace, ctx->is_enabled(kGlCullFace));
            active = true;
        }

        ~Scope() {
            if (!active || borrowed) return;
            ::glBindVertexArray(static_cast<GLuint>(saved_vao));
            ::glBindBuffer(kGlArrayBuffer, static_cast<GLuint>(saved_abuf));
            ::glBindBuffer(kGlElemArrayBuf, static_cast<GLuint>(saved_ebuf));
            ::glUseProgram(static_cast<GLuint>(saved_prog));
            ::glActiveTexture(static_cast<GLenum>(saved_act_tex));
            ::glBindTexture(kGlTexture2D, static_cast<GLuint>(saved_tex2d));
            ::glBindFramebuffer(kGlDrawFramebuffer, static_cast<GLuint>(saved_draw_fbo));
            ::glBindFramebuffer(kGlReadFramebuffer, static_cast<GLuint>(saved_read_fbo));
            ::glViewport(saved_vp[0], saved_vp[1], saved_vp[2], saved_vp[3]);
            ::glScissor(saved_sc[0], saved_sc[1], saved_sc[2], saved_sc[3]);
            auto restore_cap = [](GLenum cap, GLboolean en) {
                if (en) ::glEnable(cap);
                else ::glDisable(cap);
            };
            restore_cap(kGlScissorTest, saved_scissor);
            restore_cap(kGlBlend, saved_blend);
            restore_cap(kGlDepthTest, saved_depth);
            restore_cap(kGlStencilTest, saved_stencil);
            restore_cap(kGlCullFace, saved_cull);
        }
    };
#endif
#endif
};

#define HwScope HwState::Scope

// ============================================================================
// Lifecycle & Backend Initialization
// ============================================================================

WebGLContext::WebGLContext(int w, int h, bool webgl2) {
    _w = std::clamp(w, 1, 4096);
    _h = std::clamp(h, 1, 4096);
    _img = std::make_shared<Image>();
    _img->width = _w;
    _img->height = _h;
    _img->rgba.assign(static_cast<size_t>(_w) * static_cast<size_t>(_h) * 4u, 0);
    _depth.assign(static_cast<size_t>(_w) * static_cast<size_t>(_h), 1.0f);
    _vp_x = 0; _vp_y = 0; _vp_w = _w; _vp_h = _h;
    _sc_x = 0; _sc_y = 0; _sc_w = _w; _sc_h = _h;

    if (init_hw_backend(webgl2)) {
        _is_hw = true;
    } else {
        _is_hw = false;
        _webgl2 = false;
    }
}

WebGLContext::~WebGLContext() {
    destroy_hw_backend();
}

bool WebGLContext::init_hw_backend(bool want_webgl2) {
#if defined(BRWSR_HAS_GL) && !defined(BRWSR_KRNL)
    pthread_mutex_lock(&g_egl_mutex);
    if (!g_egl.init_locked()) {
        pthread_mutex_unlock(&g_egl_mutex);
        return false;
    }

    auto hw = std::make_unique<HwState>();
    hw->gl = g_egl.gl;
    hw->egl_dpy = g_egl.dpy;
    hw->egl_surf = g_egl.surfaceless ? kEglNoSurface : g_egl.pbuffer;
    hw->translate_to_desktop330 = false;

    // Create dedicated ES 3.0 context (fallback ES 2.0)
    const EGLint ctx3[] = { kEglContextClientVersion, 3, kEglContextMinorVersion, 0, kEglNone };
    const EGLint ctx2[] = { kEglContextClientVersion, 2, kEglNone };
    hw->egl_ctx = g_egl.eglCreateContext(g_egl.dpy, g_egl.cfg, kEglNoContext, ctx3);
    if (hw->egl_ctx != kEglNoContext) {
        hw->has_es3 = true;
    } else {
        hw->egl_ctx = g_egl.eglCreateContext(g_egl.dpy, g_egl.cfg, kEglNoContext, ctx2);
        hw->has_es3 = false;
    }
    if (hw->egl_ctx == kEglNoContext) {
        pthread_mutex_unlock(&g_egl_mutex);
        return false;
    }
    pthread_mutex_unlock(&g_egl_mutex);

    {
        HwScope scope(this, hw.get());
        if (!scope.active) {
            pthread_mutex_lock(&g_egl_mutex);
            g_egl.eglDestroyContext(hw->egl_dpy, hw->egl_ctx);
            pthread_mutex_unlock(&g_egl_mutex);
            return false;
        }
        // Verify driver version string for ES 3.0
        const char* ver = hw->gl.GetString ? reinterpret_cast<const char*>(hw->gl.GetString(kGlVersion)) : nullptr;
        if (std::getenv("BRWSR_WEBGL_TRACE")) {
            const auto* renderer = hw->gl.GetString ? hw->gl.GetString(kGlRenderer) : nullptr;
            std::fprintf(stderr, "[webgl] %s, %s\n", ver ? ver : "unknown",
                         renderer ? reinterpret_cast<const char*>(renderer) : "unknown");
        }
        if (!ver || std::strstr(ver, "OpenGL ES 3.") == nullptr) {
            hw->has_es3 = false;
        }
    }

    _hw = std::move(hw);
    _webgl2 = want_webgl2 && _hw->has_es3;
    resize_hw_fbo(_w, _h);
    return _hw->default_fbo != 0;

#elif defined(BRWSR_KRNL)
    if (!::glGetString(kGlVersion)) {
        return false;
    }
    auto hw = std::make_unique<HwState>();
    hw->gl = make_krnl_gl_api();
    hw->has_es3 = true;
    hw->translate_to_desktop330 = true;

    _hw = std::move(hw);
    _webgl2 = want_webgl2;

    {
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.GenVertexArrays) {
            _hw->gl.GenVertexArrays(1, &_hw->default_vao);
            _hw->cur_vao = _hw->default_vao;
        }
    }
    resize_hw_fbo(_w, _h);
    return _hw->default_fbo != 0;
#else
    (void)want_webgl2;
    return false;
#endif
}

void WebGLContext::destroy_hw_backend() {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (!_hw) return;
    if (_hw->batch_active) {
        _hw->leave_batch();
    }
    _batch_depth = 0;
    {
        HwScope scope(this, _hw.get());
        if (scope.active) {
            auto& g = _hw->gl;
            for (const auto& kv : _hw->buffers) if (kv.second && g.DeleteBuffers) g.DeleteBuffers(1, &kv.second);
            for (const auto& kv : _hw->shaders) if (kv.second && g.DeleteShader) g.DeleteShader(kv.second);
            for (const auto& kv : _hw->programs) if (kv.second && g.DeleteProgram) g.DeleteProgram(kv.second);
            for (const auto& kv : _hw->textures) if (kv.second && g.DeleteTextures) g.DeleteTextures(1, &kv.second);
            for (const auto& kv : _hw->vaos) if (kv.second && g.DeleteVertexArrays) g.DeleteVertexArrays(1, &kv.second);
            for (const auto& kv : _hw->fbos) if (kv.second && g.DeleteFramebuffers) g.DeleteFramebuffers(1, &kv.second);
            for (const auto& kv : _hw->rbos) if (kv.second && g.DeleteRenderbuffers) g.DeleteRenderbuffers(1, &kv.second);
            for (const auto& kv : _hw->samplers) if (kv.second && g.DeleteSamplers) g.DeleteSamplers(1, &kv.second);
            for (const auto& kv : _hw->queries) if (kv.second && g.DeleteQueries) g.DeleteQueries(1, &kv.second);
            for (const auto& kv : _hw->syncs) if (kv.second && g.DeleteSync) g.DeleteSync(kv.second);

            if (_hw->default_fbo && g.DeleteFramebuffers) g.DeleteFramebuffers(1, &_hw->default_fbo);
            if (_hw->default_color_tex && g.DeleteTextures) g.DeleteTextures(1, &_hw->default_color_tex);
            if (_hw->default_ds_rb && g.DeleteRenderbuffers) g.DeleteRenderbuffers(1, &_hw->default_ds_rb);
            if (_hw->default_stencil_rb && g.DeleteRenderbuffers) g.DeleteRenderbuffers(1, &_hw->default_stencil_rb);
            if (_hw->default_vao && g.DeleteVertexArrays) g.DeleteVertexArrays(1, &_hw->default_vao);
        }
    }
#if !defined(BRWSR_KRNL)
    if (_hw->egl_ctx != kEglNoContext) {
        pthread_mutex_lock(&g_egl_mutex);
        if (g_egl.eglGetCurrentContext && g_egl.eglGetCurrentContext() == _hw->egl_ctx) {
            g_egl.eglMakeCurrent(_hw->egl_dpy, kEglNoSurface, kEglNoSurface, kEglNoContext);
        }
        g_egl.eglDestroyContext(_hw->egl_dpy, _hw->egl_ctx);
        pthread_mutex_unlock(&g_egl_mutex);
    }
#endif
    _hw.reset();
#endif
    _is_hw = false;
}

void WebGLContext::resize_hw_fbo(int w, int h) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (!_hw) return;
    HwScope scope(this, _hw.get());
    if (!scope.active) return;
    auto& g = _hw->gl;

    if (_hw->default_fbo) g.DeleteFramebuffers(1, &_hw->default_fbo);
    if (_hw->default_color_tex) g.DeleteTextures(1, &_hw->default_color_tex);
    if (_hw->default_ds_rb) g.DeleteRenderbuffers(1, &_hw->default_ds_rb);
    if (_hw->default_stencil_rb) g.DeleteRenderbuffers(1, &_hw->default_stencil_rb);
    _hw->default_fbo = _hw->default_color_tex = _hw->default_ds_rb = _hw->default_stencil_rb = 0;

    GLint prev_tex = 0;
    GLint prev_rbo = 0;
    if (g.GetIntegerv) {
        g.GetIntegerv(kGlTextureBinding2D, &prev_tex);
        g.GetIntegerv(0x8CA7u /* GL_RENDERBUFFER_BINDING */, &prev_rbo);
    }

    g.GenFramebuffers(1, &_hw->default_fbo);
    g.BindFramebuffer(kGlFramebuffer, _hw->default_fbo);

    g.GenTextures(1, &_hw->default_color_tex);
    g.BindTexture(kGlTexture2D, _hw->default_color_tex);
    g.TexParameteri(kGlTexture2D, kGlTextureMinFilter, static_cast<GLint>(kGlNearest));
    g.TexParameteri(kGlTexture2D, kGlTextureMagFilter, static_cast<GLint>(kGlNearest));
    g.TexParameteri(kGlTexture2D, kGlTextureWrapS, static_cast<GLint>(kGlClampToEdge));
    g.TexParameteri(kGlTexture2D, kGlTextureWrapT, static_cast<GLint>(kGlClampToEdge));
    const GLint color_ifmt = _hw->has_es3 ? static_cast<GLint>(kGlRgba8) : static_cast<GLint>(kGlRgba);
    g.TexImage2D(kGlTexture2D, 0, color_ifmt, w, h, 0, kGlRgba, kGlUnsignedByte, nullptr);
    g.FramebufferTexture2D(kGlFramebuffer, kGlColorAttachment0, kGlTexture2D, _hw->default_color_tex, 0);

    // Try combined DEPTH24_STENCIL8 first, fall back to DEPTH_COMPONENT16 + STENCIL_INDEX8
    g.GenRenderbuffers(1, &_hw->default_ds_rb);
    g.BindRenderbuffer(kGlRenderbuffer, _hw->default_ds_rb);
    g.RenderbufferStorage(kGlRenderbuffer, kGlDepth24Stencil8, w, h);
    if (_hw->has_es3) {
        g.FramebufferRenderbuffer(kGlFramebuffer, kGlDepthStencilAttach, kGlRenderbuffer, _hw->default_ds_rb);
    } else {
        g.FramebufferRenderbuffer(kGlFramebuffer, kGlDepthAttachment, kGlRenderbuffer, _hw->default_ds_rb);
        g.FramebufferRenderbuffer(kGlFramebuffer, kGlStencilAttachment, kGlRenderbuffer, _hw->default_ds_rb);
    }

    if (g.CheckFramebufferStatus(kGlFramebuffer) != kGlFramebufferComplete) {
        // Fallback: separate depth16 + stencil8
        g.FramebufferRenderbuffer(kGlFramebuffer, kGlDepthAttachment, kGlRenderbuffer, 0);
        g.FramebufferRenderbuffer(kGlFramebuffer, kGlStencilAttachment, kGlRenderbuffer, 0);
        g.BindRenderbuffer(kGlRenderbuffer, _hw->default_ds_rb);
        g.RenderbufferStorage(kGlRenderbuffer, kGlDepthComponent16, w, h);
        g.FramebufferRenderbuffer(kGlFramebuffer, kGlDepthAttachment, kGlRenderbuffer, _hw->default_ds_rb);

        g.GenRenderbuffers(1, &_hw->default_stencil_rb);
        g.BindRenderbuffer(kGlRenderbuffer, _hw->default_stencil_rb);
        g.RenderbufferStorage(kGlRenderbuffer, kGlStencilIndex8, w, h);
        g.FramebufferRenderbuffer(kGlFramebuffer, kGlStencilAttachment, kGlRenderbuffer, _hw->default_stencil_rb);

        if (g.CheckFramebufferStatus(kGlFramebuffer) != kGlFramebufferComplete) {
            // Depth-only fallback
            g.FramebufferRenderbuffer(kGlFramebuffer, kGlStencilAttachment, kGlRenderbuffer, 0);
            g.DeleteRenderbuffers(1, &_hw->default_stencil_rb);
            _hw->default_stencil_rb = 0;
        }
    }

    if (g.CheckFramebufferStatus(kGlFramebuffer) != kGlFramebufferComplete) {
        g.DeleteFramebuffers(1, &_hw->default_fbo);
        _hw->default_fbo = 0;
        return;
    }

    // Clear new default drawing buffer to transparent black per WebGL spec
    g.Disable(kGlScissorTest);
    g.ColorMask(1, 1, 1, 1);
    g.DepthMask(1);
    g.ClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    if (g.ClearDepthf) g.ClearDepthf(1.0f);
    if (g.ClearStencil) g.ClearStencil(0);
    g.Clear(kGlColorBufferBit | kGlDepthBufferBit | kGlStencilBufferBit);

    // Restore user's clear/mask/scissor/viewport/FBO state
    g.ClearColor(_clear_rgba[0], _clear_rgba[1], _clear_rgba[2], _clear_rgba[3]);
    if (g.ClearDepthf) g.ClearDepthf(_clear_depth);
    if (g.ClearStencil) g.ClearStencil(_clear_stencil);
    g.ColorMask(_color_mask[0] ? 1 : 0, _color_mask[1] ? 1 : 0, _color_mask[2] ? 1 : 0, _color_mask[3] ? 1 : 0);
    g.DepthMask(_depth_mask ? 1 : 0);
    if (_scissor_test) g.Enable(kGlScissorTest);
    _hw->vp[0] = _vp_x; _hw->vp[1] = _vp_y; _hw->vp[2] = _vp_w; _hw->vp[3] = _vp_h;
    _hw->sc[0] = _sc_x; _hw->sc[1] = _sc_y; _hw->sc[2] = _sc_w; _hw->sc[3] = _sc_h;
    g.Viewport(_vp_x, _vp_y, _vp_w, _vp_h);
    g.Scissor(_sc_x, _sc_y, _sc_w, _sc_h);

    g.BindTexture(kGlTexture2D, static_cast<GLuint>(prev_tex));
    g.BindRenderbuffer(kGlRenderbuffer, static_cast<GLuint>(prev_rbo));
    _hw->cur_draw_fbo = _hw->resolve_fbo(_bound_draw_fbo);
    _hw->cur_read_fbo = _hw->resolve_fbo(_bound_read_fbo);
    g.BindFramebuffer(kGlDrawFramebuffer, _hw->cur_draw_fbo);
    g.BindFramebuffer(kGlReadFramebuffer, _hw->cur_read_fbo);

    // Drain any fallback-probe errors cleanly
    while (g.GetError() != kGlNoError) {}
    _dirty_readback = false;
#else
    (void)w; (void)h;
#endif
}

void WebGLContext::resize(int w, int h) {
    _w = std::clamp(w, 1, 4096);
    _h = std::clamp(h, 1, 4096);
    _img = std::make_shared<Image>();
    _img->width = _w;
    _img->height = _h;
    _img->rgba.assign(static_cast<size_t>(_w) * static_cast<size_t>(_h) * 4u, 0);
    _depth.assign(static_cast<size_t>(_w) * static_cast<size_t>(_h), 1.0f);
    _vp_x = 0; _vp_y = 0; _vp_w = _w; _vp_h = _h;
    _sc_x = 0; _sc_y = 0; _sc_w = _w; _sc_h = _h;
    _dirty_readback = false;
    if (_is_hw) {
        resize_hw_fbo(_w, _h);
    }
}

uint32_t WebGLContext::hw_color_texture() const {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) return static_cast<uint32_t>(_hw->default_color_tex);
#endif
    return 0;
}

const std::shared_ptr<Image>& WebGLContext::image() const {
    if (_dirty_readback) sync_readback();
    return _img;
}

void WebGLContext::sync_readback() const {
    if (!_is_hw) {
        _dirty_readback = false;
        return;
    }
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (!_hw || !_hw->default_fbo || !_img) {
        _dirty_readback = false;
        return;
    }
    HwScope scope(this, _hw.get());
    if (!scope.active) return;
    auto& g = _hw->gl;

    // Ensure default FBO is bound for reading and pack parameters are tight RGBA8
    if (_bound_pixel_pack_buf != 0) g.BindBuffer(kGlPixelPackBuffer, 0);
    g.BindFramebuffer(kGlReadFramebuffer, _hw->default_fbo);
    if (_hw->has_es3 && g.ReadBuffer) g.ReadBuffer(kGlColorAttachment0);
    g.PixelStorei(kGlPackAlignment, 1);
    if (_hw->has_es3) {
        g.PixelStorei(kGlPackRowLength, 0);
        g.PixelStorei(kGlPackSkipRows, 0);
        g.PixelStorei(kGlPackSkipPixels, 0);
    }

    const size_t row_bytes = static_cast<size_t>(_w) * 4u;
    const size_t total_bytes = row_bytes * static_cast<size_t>(_h);
    if (_hw->readback_scratch.size() != total_bytes) _hw->readback_scratch.resize(total_bytes);
    g.ReadPixels(0, 0, _w, _h, kGlRgba, kGlUnsignedByte, _hw->readback_scratch.data());

    {
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(_img->pixels_mu);
#endif
        _img->width = _w;
        _img->height = _h;
        if (_img->rgba.size() != total_bytes) _img->rgba.resize(total_bytes);
        // Flip Y from OpenGL bottom-left origin to DOM top-left byte-order RGBA8 (big-endian safe)
        for (int y = 0; y < _h; ++y) {
            const uint8_t* src_row = _hw->readback_scratch.data() + static_cast<size_t>(_h - 1 - y) * row_bytes;
            uint8_t* dst_row = _img->rgba.data() + static_cast<size_t>(y) * row_bytes;
            std::memcpy(dst_row, src_row, row_bytes);
        }
        _img->anim_version.fetch_add(1u, std::memory_order_release);
        _img->content_version.fetch_add(1u, std::memory_order_release);
    }

    // Restore pack state and read FBO
    g.PixelStorei(kGlPackAlignment, _pack_alignment);
    if (_hw->has_es3) {
        g.PixelStorei(kGlPackRowLength, _pack_row_length);
        g.PixelStorei(kGlPackSkipRows, _pack_skip_rows);
        g.PixelStorei(kGlPackSkipPixels, _pack_skip_pixels);
    }
    if (_bound_pixel_pack_buf != 0) {
        g.BindBuffer(kGlPixelPackBuffer, _hw->lookup(_hw->buffers, _bound_pixel_pack_buf));
    }
    g.BindFramebuffer(kGlReadFramebuffer, _hw->resolve_fbo(_bound_read_fbo));
    if (_hw->has_es3 && g.ReadBuffer) g.ReadBuffer(_hw->cur_read_buf);
    _dirty_readback = false;
#endif
}

void WebGLContext::begin_batch() {
    ++_batch_depth;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_batch_depth == 1 && _is_hw && _hw) {
        _hw->enter_batch(this);
    }
#endif
}

void WebGLContext::end_batch() {
    if (_batch_depth <= 0) return;
    --_batch_depth;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_batch_depth == 0 && _hw && _hw->batch_active) {
        _hw->leave_batch();
    }
#endif
}

// ============================================================================
// Context Queries
// ============================================================================

uint32_t WebGLContext::get_error() {
    if (_sw_error != kGlNoError) {
        uint32_t e = _sw_error;
        _sw_error = kGlNoError;
        return e;
    }
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.GetError) return _hw->gl.GetError();
    }
#endif
    return kGlNoError;
}

std::vector<std::string> WebGLContext::get_supported_extensions() const {
    if (!_is_hw) {
        return {
            "OES_element_index_uint",
            "WEBGL_debug_renderer_info",
            "WEBGL_lose_context",
        };
    }
    std::vector<std::string> exts;
    if (_webgl2) {
        exts = {
            "EXT_color_buffer_float",
            "EXT_color_buffer_half_float",
            "EXT_texture_filter_anisotropic",
            "OES_texture_float_linear",
            "WEBGL_debug_renderer_info",
            "WEBGL_lose_context",
        };
    } else {
        exts = {
            "ANGLE_instanced_arrays",
            "EXT_blend_minmax",
            "EXT_color_buffer_half_float",
            "EXT_frag_depth",
            "EXT_shader_texture_lod",
            "EXT_texture_filter_anisotropic",
            "OES_element_index_uint",
            "OES_standard_derivatives",
            "OES_texture_float",
            "OES_texture_float_linear",
            "OES_texture_half_float",
            "OES_texture_half_float_linear",
            "OES_vertex_array_object",
            "WEBGL_color_buffer_float",
            "WEBGL_debug_renderer_info",
            "WEBGL_depth_texture",
            "WEBGL_draw_buffers",
            "WEBGL_lose_context",
        };
    }
    return exts;
}

std::string WebGLContext::get_string_param(uint32_t pname) const {
    std::string drv_vendor = "brwsr";
    std::string drv_renderer = "brwsr Software WebGL";
    std::string drv_version = "1.0";
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.GetString) {
            if (const auto* s = _hw->gl.GetString(kGlVendor)) drv_vendor = reinterpret_cast<const char*>(s);
            if (const auto* s = _hw->gl.GetString(kGlRenderer)) drv_renderer = reinterpret_cast<const char*>(s);
            if (const auto* s = _hw->gl.GetString(kGlVersion)) drv_version = reinterpret_cast<const char*>(s);
        }
    }
#endif
    switch (pname) {
    case kGlVendor:
    case kWebGlUnmaskedVendor:
        return drv_vendor;
    case kGlRenderer:
    case kWebGlUnmaskedRenderer:
        return drv_renderer;
    case kGlVersion:
        return _webgl2 ? ("WebGL 2.0 (" + drv_version + ")") : ("WebGL 1.0 (" + drv_version + ")");
    case kGlShadingLanguageVer:
        return _webgl2 ? "WebGL GLSL ES 3.00" : "WebGL GLSL ES 1.00";
    default:
        return "";
    }
}

bool WebGLContext::get_int_param(uint32_t pname, int out[4], int& count) const {
    count = 1;
    out[0] = out[1] = out[2] = out[3] = 0;

    // WebGL-managed bindings & unpack/pack parameters (must return WebGL handles, not raw GL IDs)
    switch (pname) {
    case kWebGlUnpackFlipY:          out[0] = _unpack_flip_y ? 1 : 0; return true;
    case kWebGlUnpackPremulAlpha:    out[0] = _unpack_premultiply_alpha ? 1 : 0; return true;
    case kWebGlUnpackColorspace:     out[0] = _unpack_colorspace_conv; return true;
    case kGlUnpackAlignment:         out[0] = _unpack_alignment; return true;
    case kGlPackAlignment:           out[0] = _pack_alignment; return true;
    case kGlUnpackRowLength:         out[0] = _unpack_row_length; return true;
    case kGlUnpackSkipRows:          out[0] = _unpack_skip_rows; return true;
    case kGlUnpackSkipPixels:        out[0] = _unpack_skip_pixels; return true;
    case kGlUnpackImageHeight:       out[0] = _unpack_image_height; return true;
    case kGlUnpackSkipImages:        out[0] = _unpack_skip_images; return true;
    case kGlPackRowLength:           out[0] = _pack_row_length; return true;
    case kGlPackSkipRows:            out[0] = _pack_skip_rows; return true;
    case kGlPackSkipPixels:          out[0] = _pack_skip_pixels; return true;
    case kGlFramebufferBinding:      out[0] = static_cast<int>(_bound_draw_fbo); return true;
    case kGlReadFramebufferBind:     out[0] = static_cast<int>(_bound_read_fbo); return true;
    case kGlCurrentProgram:          out[0] = static_cast<int>(_bound_program); return true;
    case kGlVertexArrayBinding:      out[0] = static_cast<int>(_bound_vao); return true;
    case kGlArrayBufferBinding:      out[0] = static_cast<int>(_bound_array_buf); return true;
    case kGlElemArrayBufBinding:     out[0] = static_cast<int>(_bound_elem_buf); return true;
    case kGlActiveTexture:           out[0] = static_cast<int>(kGlTexture0 + _active_tex_unit); return true;
    case kGlViewport:
        count = 4;
        out[0] = _vp_x; out[1] = _vp_y; out[2] = _vp_w; out[3] = _vp_h;
        return true;
    case kGlScissorBox:
        count = 4;
        out[0] = _sc_x; out[1] = _sc_y; out[2] = _sc_w; out[3] = _sc_h;
        return true;
    case kGlColorWritemask:
        count = 4;
        for (int i = 0; i < 4; ++i) out[i] = _color_mask[i] ? 1 : 0;
        return true;
    default:
        break;
    }

    // Strict whitelist of fixed-size (1 or 2 element) WebGL 1/2 integer/enum/bool parameters.
    // Never forward arbitrary/variable-length enums (e.g. GL_COMPRESSED_TEXTURE_FORMATS) to glGetIntegerv.
    int expected_count = 0;
    switch (pname) {
    case kGlMaxViewportDims:
        expected_count = 2;
        break;
    case kGlMaxTextureSize:
    case kGlMaxCubeMapTextureSize:
    case kGlMaxRenderbufferSize:
    case kGlMaxVertexAttribs:
    case kGlMaxTexImageUnits:
    case kGlMaxVertexTexUnits:
    case kGlMaxCombinedTexUnits:
    case kGlMaxVaryingVecs:
    case kGlMaxVertexUniformVecs:
    case kGlMaxFragUniformVecs:
    case kGlMaxDrawBuffers:
    case kGlMaxColorAttachments:
    case kGlMaxUniformBufBindings:
    case kGlMax3DTextureSize:
    case kGlMaxArrayTexLayers:
    case kGlSubpixelBits:
    case kGlRedBits:
    case kGlGreenBits:
    case kGlBlueBits:
    case kGlAlphaBits:
    case kGlDepthBits:
    case kGlStencilBits:
    case 0x0B45u: // GL_CULL_FACE_MODE
    case 0x0B46u: // GL_FRONT_FACE
    case 0x0B72u: // GL_DEPTH_WRITEMASK
    case 0x0B74u: // GL_DEPTH_FUNC
    case 0x0B91u: // GL_STENCIL_CLEAR_VALUE
    case 0x0B92u: // GL_STENCIL_FUNC
    case 0x0B93u: // GL_STENCIL_VALUE_MASK
    case 0x0B94u: // GL_STENCIL_FAIL
    case 0x0B95u: // GL_STENCIL_PASS_DEPTH_FAIL
    case 0x0B96u: // GL_STENCIL_PASS_DEPTH_PASS
    case 0x0B97u: // GL_STENCIL_REF
    case 0x0B98u: // GL_STENCIL_WRITEMASK
    case 0x0BE0u: // GL_BLEND_DST
    case 0x0BE1u: // GL_BLEND_SRC
    case 0x0C02u: // GL_READ_BUFFER
    case 0x8009u: // GL_BLEND_EQUATION / GL_BLEND_EQUATION_RGB
    case 0x80A8u: // GL_SAMPLE_BUFFERS
    case 0x80A9u: // GL_SAMPLES
    case 0x80ABu: // GL_SAMPLE_COVERAGE_INVERT
    case 0x80C8u: // GL_BLEND_DST_RGB
    case 0x80C9u: // GL_BLEND_SRC_RGB
    case 0x80CAu: // GL_BLEND_DST_ALPHA
    case 0x80CBu: // GL_BLEND_SRC_ALPHA
    case 0x80E8u: // GL_MAX_ELEMENTS_VERTICES
    case 0x80E9u: // GL_MAX_ELEMENTS_INDICES
    case 0x8192u: // GL_GENERATE_MIPMAP_HINT
    case 0x86A2u: // GL_NUM_COMPRESSED_TEXTURE_FORMATS
    case 0x8800u: // GL_STENCIL_BACK_FUNC
    case 0x8801u: // GL_STENCIL_BACK_FAIL
    case 0x8802u: // GL_STENCIL_BACK_PASS_DEPTH_FAIL
    case 0x8803u: // GL_STENCIL_BACK_PASS_DEPTH_PASS
    case 0x8825u: case 0x8826u: case 0x8827u: case 0x8828u: // GL_DRAW_BUFFER0..3
    case 0x8829u: case 0x882Au: case 0x882Bu: case 0x882Cu: // GL_DRAW_BUFFER4..7
    case 0x882Du: case 0x882Eu: case 0x882Fu: case 0x8830u: // GL_DRAW_BUFFER8..11
    case 0x8831u: case 0x8832u: case 0x8833u: case 0x8834u: // GL_DRAW_BUFFER12..15
    case 0x883Du: // GL_BLEND_EQUATION_ALPHA
    case 0x8904u: // GL_MIN_PROGRAM_TEXEL_OFFSET
    case 0x8A2Bu: // GL_MAX_VERTEX_UNIFORM_BLOCKS
    case 0x8A2Du: // GL_MAX_FRAGMENT_UNIFORM_BLOCKS
    case 0x8A2Eu: // GL_MAX_COMBINED_UNIFORM_BLOCKS
    case 0x8A30u: // GL_MAX_UNIFORM_BLOCK_SIZE
    case 0x8A31u: // GL_MAX_COMBINED_VERTEX_UNIFORM_COMPONENTS
    case 0x8A33u: // GL_MAX_COMBINED_FRAGMENT_UNIFORM_COMPONENTS
    case 0x8A34u: // GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT
    case 0x8B49u: // GL_MAX_FRAGMENT_UNIFORM_COMPONENTS
    case 0x8B4Au: // GL_MAX_VERTEX_UNIFORM_COMPONENTS
    case 0x8B4Bu: // GL_MAX_VARYING_COMPONENTS
    case 0x8B8Bu: // GL_FRAGMENT_SHADER_DERIVATIVE_HINT
    case 0x8B9Au: // GL_IMPLEMENTATION_COLOR_READ_TYPE
    case 0x8B9Bu: // GL_IMPLEMENTATION_COLOR_READ_FORMAT
    case 0x8C80u: // GL_MAX_TRANSFORM_FEEDBACK_SEPARATE_COMPONENTS
    case 0x8C8Au: // GL_MAX_TRANSFORM_FEEDBACK_INTERLEAVED_COMPONENTS
    case 0x8C8Bu: // GL_MAX_TRANSFORM_FEEDBACK_SEPARATE_ATTRIBS
    case 0x8CA3u: // GL_STENCIL_BACK_REF
    case 0x8CA4u: // GL_STENCIL_BACK_VALUE_MASK
    case 0x8CA5u: // GL_STENCIL_BACK_WRITEMASK
    case 0x8D57u: // GL_MAX_SAMPLES
    case 0x8D6Bu: // GL_MAX_ELEMENT_INDEX
    case 0x8E4Fu: // GL_MAX_PROGRAM_TEXEL_OFFSET
    case 0x9111u: // GL_MAX_SERVER_WAIT_TIMEOUT
    case 0x9122u: // GL_MAX_VERTEX_OUTPUT_COMPONENTS
    case 0x9125u: // GL_MAX_FRAGMENT_INPUT_COMPONENTS
        expected_count = 1;
        break;
    default:
        if (_sw_error == kGlNoError) _sw_error = kGlInvalidEnum;
        count = 0;
        return false;
    }

    count = expected_count;

#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.GetIntegerv) {
            GLint tmp[4] = {0, 0, 0, 0};
            _hw->gl.GetIntegerv(pname, tmp);
            for (int i = 0; i < count; ++i) out[i] = static_cast<int>(tmp[i]);
            return true;
        }
    }
#endif

    // Software fallback defaults
    switch (pname) {
    case kGlMaxTextureSize:
    case kGlMaxCubeMapTextureSize:
    case kGlMaxRenderbufferSize:   out[0] = 4096; return true;
    case kGlMaxViewportDims:       count = 2; out[0] = 4096; out[1] = 4096; return true;
    case kGlMaxVertexAttribs:      out[0] = 16; return true;
    case kGlMaxTexImageUnits:
    case kGlMaxVertexTexUnits:
    case kGlMaxCombinedTexUnits:   out[0] = 16; return true;
    case kGlMaxVaryingVecs:        out[0] = 15; return true;
    case kGlMaxVertexUniformVecs:
    case kGlMaxFragUniformVecs:    out[0] = 256; return true;
    case kGlMaxDrawBuffers:
    case kGlMaxColorAttachments:   out[0] = 4; return true;
    case kGlMaxUniformBufBindings: out[0] = 24; return true;
    case kGlMax3DTextureSize:
    case kGlMaxArrayTexLayers:     out[0] = 256; return true;
    case kGlSubpixelBits:
    case kGlRedBits:
    case kGlGreenBits:
    case kGlBlueBits:
    case kGlAlphaBits:
    case kGlStencilBits:           out[0] = 8; return true;
    case kGlDepthBits:             out[0] = 24; return true;
    case 0x0B72u:                  out[0] = _depth_mask ? 1 : 0; return true;
    case 0x0B74u:                  out[0] = static_cast<int>(_depth_func); return true;
    default:                       return false;
    }
}

bool WebGLContext::get_float_param(uint32_t pname, float out[4], int& count) const {
    count = 0;
    out[0] = out[1] = out[2] = out[3] = 0.0f;

    // Strict whitelist of fixed-size (1, 2, or 4 element) WebGL 1/2 float parameters.
    switch (pname) {
    case kGlColorClearValue:
    case kGlBlendColor:
        count = 4;
        break;
    case kGlDepthRange:
    case kGlAliasedLineWidthRange:
    case kGlAliasedPointSizeRange:
        count = 2;
        break;
    case kGlDepthClearValue:
    case kGlLineWidthParam:
    case kGlPolygonOffsetFactor:
    case kGlPolygonOffsetUnits:
    case kGlSampleCoverageValue:
    case 0x84FFu: // GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT
    case 0x84FDu: // GL_MAX_TEXTURE_LOD_BIAS
        count = 1;
        break;
    default:
        if (_sw_error == kGlNoError) _sw_error = kGlInvalidEnum;
        return false;
    }

#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.GetFloatv) {
            _hw->gl.GetFloatv(pname, out);
            return true;
        }
    }
#endif

    switch (pname) {
    case kGlColorClearValue:
        for (int i = 0; i < 4; ++i) out[i] = _clear_rgba[i];
        return true;
    case kGlBlendColor:
        for (int i = 0; i < 4; ++i) out[i] = _blend_color[i];
        return true;
    case kGlDepthRange:
        out[0] = _depth_range[0]; out[1] = _depth_range[1];
        return true;
    case kGlAliasedLineWidthRange:
        out[0] = 1.0f; out[1] = 1.0f;
        return true;
    case kGlAliasedPointSizeRange:
        out[0] = 1.0f; out[1] = 64.0f;
        return true;
    case kGlDepthClearValue:     out[0] = _clear_depth; return true;
    case kGlLineWidthParam:      out[0] = _line_width; return true;
    case kGlPolygonOffsetFactor: out[0] = _poly_offset_factor; return true;
    case kGlPolygonOffsetUnits:  out[0] = _poly_offset_units; return true;
    case kGlSampleCoverageValue: out[0] = _sample_cov_val; return true;
    case 0x84FFu:                out[0] = 1.0f; return true;
    case 0x84FDu:                out[0] = 0.0f; return true;
    default:                     return false;
    }
}

bool WebGLContext::is_enabled(uint32_t cap) const {
    switch (cap) {
    case kGlDepthTest:             return _depth_test;
    case kGlBlend:                 return _blend;
    case kGlScissorTest:           return _scissor_test;
    case kGlStencilTest:           return _stencil_test;
    case kGlCullFace:              return _cull_face;
    case kGlDither:                return _dither;
    case kGlPolygonOffsetFill:     return _polygon_offset_fill;
    case kGlSampleAlphaToCoverage: return _sample_alpha_to_coverage;
    case kGlSampleCoverageCap:     return _sample_coverage_cap;
    case kGlRasterizerDiscard:     return _rasterizer_discard;
    default:
        break;
    }
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.IsEnabled) return _hw->gl.IsEnabled(cap) != 0;
    }
#endif
    return false;
}

// ============================================================================
// Viewport, Scissor & Clearing
// ============================================================================

void WebGLContext::viewport(int x, int y, int w, int h) {
    _vp_x = x; _vp_y = y;
    _vp_w = std::max(0, w);
    _vp_h = std::max(0, h);
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        _hw->vp[0] = _vp_x; _hw->vp[1] = _vp_y; _hw->vp[2] = _vp_w; _hw->vp[3] = _vp_h;
        HwScope scope(this, _hw.get());
        if (scope.active) _hw->gl.Viewport(_vp_x, _vp_y, _vp_w, _vp_h);
        return;
    }
#endif
    _vp_w = std::max(1, _vp_w);
    _vp_h = std::max(1, _vp_h);
}

void WebGLContext::scissor(int x, int y, int w, int h) {
    _sc_x = x; _sc_y = y;
    _sc_w = std::max(0, w);
    _sc_h = std::max(0, h);
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        _hw->sc[0] = _sc_x; _hw->sc[1] = _sc_y; _hw->sc[2] = _sc_w; _hw->sc[3] = _sc_h;
        HwScope scope(this, _hw.get());
        if (scope.active) _hw->gl.Scissor(_sc_x, _sc_y, _sc_w, _sc_h);
    }
#endif
}

void WebGLContext::clear_color(float r, float g, float b, float a) {
    _clear_rgba[0] = r; _clear_rgba[1] = g; _clear_rgba[2] = b; _clear_rgba[3] = a;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active) _hw->gl.ClearColor(r, g, b, a);
    }
#endif
}

void WebGLContext::clear_depth(float d) {
    _clear_depth = std::clamp(d, 0.0f, 1.0f);
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.ClearDepthf) _hw->gl.ClearDepthf(_clear_depth);
    }
#endif
}

void WebGLContext::clear_stencil(int s) {
    _clear_stencil = s;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.ClearStencil) _hw->gl.ClearStencil(s);
    }
#endif
}

void WebGLContext::clear(uint32_t mask) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active) {
            _hw->gl.Viewport(_vp_x, _vp_y, _vp_w, _vp_h);
            _hw->gl.Scissor(_sc_x, _sc_y, _sc_w, _sc_h);
            _hw->gl.Clear(mask);
            if (_bound_draw_fbo == 0) _dirty_readback = true;
        }
        return;
    }
#endif
    const uint8_t cr = f_to_u8(_clear_rgba[0]);
    const uint8_t cg = f_to_u8(_clear_rgba[1]);
    const uint8_t cb = f_to_u8(_clear_rgba[2]);
    const uint8_t ca = f_to_u8(_clear_rgba[3]);

    int x0 = 0, y0 = 0, x1 = _w, y1 = _h;
    if (_scissor_test) {
        x0 = std::clamp(_sc_x, 0, _w);
        x1 = std::clamp(_sc_x + _sc_w, 0, _w);
        int top = _h - (_sc_y + _sc_h);
        int bot = _h - _sc_y;
        y0 = std::clamp(top, 0, _h);
        y1 = std::clamp(bot, 0, _h);
    }

    {
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(_img->pixels_mu);
#endif
        for (int y = y0; y < y1; ++y) {
            for (int x = x0; x < x1; ++x) {
                const size_t idx = static_cast<size_t>(y) * static_cast<size_t>(_w) + static_cast<size_t>(x);
                if (mask & kGlColorBufferBit) {
                    uint8_t* p = _img->rgba.data() + idx * 4u;
                    p[0] = cr; p[1] = cg; p[2] = cb; p[3] = ca;
                }
                if (mask & kGlDepthBufferBit) {
                    _depth[idx] = _clear_depth;
                }
            }
        }
        _img->anim_version.fetch_add(1u, std::memory_order_release);
        _img->content_version.fetch_add(1u, std::memory_order_release);
    }
}

void WebGLContext::clear_buffer_fv(uint32_t buffer, int drawbuffer, const float* values) {
    if (!values) return;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.ClearBufferfv) {
            _hw->gl.ClearBufferfv(buffer, drawbuffer, values);
            if (_bound_draw_fbo == 0) _dirty_readback = true;
        }
        return;
    }
#endif
    if (buffer == kGlColor && drawbuffer == 0) {
        float prev[4] = {_clear_rgba[0], _clear_rgba[1], _clear_rgba[2], _clear_rgba[3]};
        clear_color(values[0], values[1], values[2], values[3]);
        clear(kGlColorBufferBit);
        clear_color(prev[0], prev[1], prev[2], prev[3]);
    } else if (buffer == kGlDepth) {
        float prev = _clear_depth;
        clear_depth(values[0]);
        clear(kGlDepthBufferBit);
        clear_depth(prev);
    }
}

void WebGLContext::clear_buffer_iv(uint32_t buffer, int drawbuffer, const int32_t* values) {
    if (!values) return;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.ClearBufferiv) {
            _hw->gl.ClearBufferiv(buffer, drawbuffer, values);
            if (_bound_draw_fbo == 0) _dirty_readback = true;
        }
        return;
    }
#endif
    (void)buffer; (void)drawbuffer;
}

void WebGLContext::clear_buffer_uiv(uint32_t buffer, int drawbuffer, const uint32_t* values) {
    if (!values) return;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.ClearBufferuiv) {
            _hw->gl.ClearBufferuiv(buffer, drawbuffer, values);
            if (_bound_draw_fbo == 0) _dirty_readback = true;
        }
        return;
    }
#endif
    (void)buffer; (void)drawbuffer;
}

void WebGLContext::clear_buffer_fi(uint32_t buffer, int drawbuffer, float depth, int stencil) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.ClearBufferfi) {
            _hw->gl.ClearBufferfi(buffer, drawbuffer, depth, stencil);
            if (_bound_draw_fbo == 0) _dirty_readback = true;
        }
        return;
    }
#endif
    (void)buffer; (void)drawbuffer; (void)depth; (void)stencil;
}

// ============================================================================
// State Management
// ============================================================================

void WebGLContext::enable(uint32_t cap) {
    if (cap == kGlDepthTest) _depth_test = true;
    else if (cap == kGlBlend) _blend = true;
    else if (cap == kGlScissorTest) _scissor_test = true;
    else if (cap == kGlStencilTest) _stencil_test = true;
    else if (cap == kGlCullFace) _cull_face = true;
    else if (cap == kGlDither) _dither = true;
    else if (cap == kGlPolygonOffsetFill) _polygon_offset_fill = true;
    else if (cap == kGlSampleAlphaToCoverage) _sample_alpha_to_coverage = true;
    else if (cap == kGlSampleCoverageCap) _sample_coverage_cap = true;
    else if (cap == kGlRasterizerDiscard) _rasterizer_discard = true;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active) _hw->gl.Enable(cap);
    }
#endif
}

void WebGLContext::disable(uint32_t cap) {
    if (cap == kGlDepthTest) _depth_test = false;
    else if (cap == kGlBlend) _blend = false;
    else if (cap == kGlScissorTest) _scissor_test = false;
    else if (cap == kGlStencilTest) _stencil_test = false;
    else if (cap == kGlCullFace) _cull_face = false;
    else if (cap == kGlDither) _dither = false;
    else if (cap == kGlPolygonOffsetFill) _polygon_offset_fill = false;
    else if (cap == kGlSampleAlphaToCoverage) _sample_alpha_to_coverage = false;
    else if (cap == kGlSampleCoverageCap) _sample_coverage_cap = false;
    else if (cap == kGlRasterizerDiscard) _rasterizer_discard = false;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active) _hw->gl.Disable(cap);
    }
#endif
}

void WebGLContext::blend_func(uint32_t sfactor, uint32_t dfactor) {
    _blend_src = sfactor;
    _blend_dst = dfactor;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active) _hw->gl.BlendFunc(sfactor, dfactor);
    }
#endif
}

void WebGLContext::blend_func_separate(uint32_t src_rgb, uint32_t dst_rgb, uint32_t src_alpha, uint32_t dst_alpha) {
    _blend_src = src_rgb;
    _blend_dst = dst_rgb;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.BlendFuncSeparate) {
            _hw->gl.BlendFuncSeparate(src_rgb, dst_rgb, src_alpha, dst_alpha);
        }
    }
#else
    (void)src_alpha; (void)dst_alpha;
#endif
}

void WebGLContext::blend_equation(uint32_t mode) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.BlendEquation) _hw->gl.BlendEquation(mode);
    }
#else
    (void)mode;
#endif
}

void WebGLContext::blend_equation_separate(uint32_t mode_rgb, uint32_t mode_alpha) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.BlendEquationSeparate) _hw->gl.BlendEquationSeparate(mode_rgb, mode_alpha);
    }
#else
    (void)mode_rgb; (void)mode_alpha;
#endif
}

void WebGLContext::blend_color(float r, float g, float b, float a) {
    _blend_color[0] = r; _blend_color[1] = g; _blend_color[2] = b; _blend_color[3] = a;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.BlendColor) _hw->gl.BlendColor(r, g, b, a);
    }
#endif
}

void WebGLContext::depth_func(uint32_t func) {
    _depth_func = func;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active) _hw->gl.DepthFunc(func);
    }
#endif
}

void WebGLContext::depth_mask(bool flag) {
    _depth_mask = flag;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active) _hw->gl.DepthMask(flag ? 1 : 0);
    }
#endif
}

void WebGLContext::depth_range(float znear, float zfar) {
    _depth_range[0] = znear; _depth_range[1] = zfar;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.DepthRangef) _hw->gl.DepthRangef(znear, zfar);
    }
#endif
}

void WebGLContext::color_mask(bool r, bool g, bool b, bool a) {
    _color_mask[0] = r; _color_mask[1] = g; _color_mask[2] = b; _color_mask[3] = a;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active) _hw->gl.ColorMask(r ? 1 : 0, g ? 1 : 0, b ? 1 : 0, a ? 1 : 0);
    }
#endif
}

void WebGLContext::cull_face(uint32_t mode) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active) _hw->gl.CullFace(mode);
    }
#else
    (void)mode;
#endif
}

void WebGLContext::front_face(uint32_t mode) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active) _hw->gl.FrontFace(mode);
    }
#else
    (void)mode;
#endif
}

void WebGLContext::line_width(float width) {
    _line_width = width;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.LineWidth) _hw->gl.LineWidth(width);
    }
#endif
}

void WebGLContext::polygon_offset(float factor, float units) {
    _poly_offset_factor = factor; _poly_offset_units = units;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.PolygonOffset) _hw->gl.PolygonOffset(factor, units);
    }
#endif
}

void WebGLContext::stencil_func(uint32_t func, int ref, uint32_t mask) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.StencilFunc) _hw->gl.StencilFunc(func, ref, mask);
    }
#else
    (void)func; (void)ref; (void)mask;
#endif
}

void WebGLContext::stencil_func_separate(uint32_t face, uint32_t func, int ref, uint32_t mask) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.StencilFuncSeparate) _hw->gl.StencilFuncSeparate(face, func, ref, mask);
    }
#else
    (void)face; (void)func; (void)ref; (void)mask;
#endif
}

void WebGLContext::stencil_op(uint32_t fail, uint32_t zfail, uint32_t zpass) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.StencilOp) _hw->gl.StencilOp(fail, zfail, zpass);
    }
#else
    (void)fail; (void)zfail; (void)zpass;
#endif
}

void WebGLContext::stencil_op_separate(uint32_t face, uint32_t fail, uint32_t zfail, uint32_t zpass) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.StencilOpSeparate) _hw->gl.StencilOpSeparate(face, fail, zfail, zpass);
    }
#else
    (void)face; (void)fail; (void)zfail; (void)zpass;
#endif
}

void WebGLContext::stencil_mask(uint32_t mask) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.StencilMask) _hw->gl.StencilMask(mask);
    }
#else
    (void)mask;
#endif
}

void WebGLContext::stencil_mask_separate(uint32_t face, uint32_t mask) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.StencilMaskSeparate) _hw->gl.StencilMaskSeparate(face, mask);
    }
#else
    (void)face; (void)mask;
#endif
}

void WebGLContext::sample_coverage(float value, bool invert) {
    _sample_cov_val = value;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.SampleCoverage) _hw->gl.SampleCoverage(value, invert ? 1 : 0);
    }
#else
    (void)invert;
#endif
}

void WebGLContext::hint(uint32_t target, uint32_t mode) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.Hint) _hw->gl.Hint(target, mode);
    }
#else
    (void)target; (void)mode;
#endif
}

void WebGLContext::flush() {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.Flush) _hw->gl.Flush();
    }
#endif
}

void WebGLContext::finish() {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.Finish) _hw->gl.Finish();
    }
#endif
}

// ============================================================================
// Buffers & Vertex Array Objects
// ============================================================================

uint32_t WebGLContext::create_buffer() {
    uint32_t id = _next_id++;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.GenBuffers) {
            GLuint gl_id = 0;
            _hw->gl.GenBuffers(1, &gl_id);
            _hw->buffers[id] = gl_id;
        }
        return id;
    }
#endif
    _buffers[id] = Buffer{};
    return id;
}

void WebGLContext::delete_buffer(uint32_t id) {
    if (_bound_array_buf == id) _bound_array_buf = 0;
    if (_bound_elem_buf == id) _bound_elem_buf = 0;
    if (_bound_pixel_unpack_buf == id) _bound_pixel_unpack_buf = 0;
    if (_bound_pixel_pack_buf == id) _bound_pixel_pack_buf = 0;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        _hw->buffer_sizes.erase(id);
        for (auto& kv : _hw->vao_elem_buf) {
            if (kv.second == id) kv.second = 0;
        }
        for (auto& vao_kv : _hw->vao_attribs) {
            for (auto& attr_kv : vao_kv.second) {
                if (attr_kv.second.buffer_id == id) attr_kv.second.buffer_id = 0;
            }
        }
        for (auto& kv : _hw->bound_target_buf) {
            if (kv.second == id) kv.second = 0;
        }
        auto it = _hw->buffers.find(id);
        if (it != _hw->buffers.end()) {
            GLuint gl_id = it->second;
            _hw->buffers.erase(it);
            if (_hw->cur_array_buf == gl_id) _hw->cur_array_buf = 0;
            if (_hw->cur_elem_buf == gl_id) _hw->cur_elem_buf = 0;
            HwScope scope(this, _hw.get());
            if (scope.active && _hw->gl.DeleteBuffers && gl_id) _hw->gl.DeleteBuffers(1, &gl_id);
        }
        return;
    }
#endif
    _buffers.erase(id);
}

void WebGLContext::bind_buffer(uint32_t target, uint32_t id) {
    if (target == kGlArrayBuffer) _bound_array_buf = id;
    else if (target == kGlElemArrayBuf) _bound_elem_buf = id;
    else if (target == kGlPixelUnpackBuffer) _bound_pixel_unpack_buf = id;
    else if (target == kGlPixelPackBuffer) _bound_pixel_pack_buf = id;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        _hw->bound_target_buf[target] = id;
        if (target == kGlElemArrayBuf) _hw->vao_elem_buf[_bound_vao] = id;
        GLuint gl_id = _hw->lookup(_hw->buffers, id);
        if (target == kGlArrayBuffer) _hw->cur_array_buf = gl_id;
        else if (target == kGlElemArrayBuf) _hw->cur_elem_buf = gl_id;
        HwScope scope(this, _hw.get());
        if (scope.active) _hw->gl.BindBuffer(target, gl_id);
        return;
    }
#endif
}

void WebGLContext::buffer_data(uint32_t target, const uint8_t* data, size_t len, uint32_t usage) {
    if (static_cast<uint64_t>(len) > kMaxWebGlBufferBytes) {
        if (_sw_error == kGlNoError) _sw_error = kGlOutOfMemory;
        return;
    }
    auto target_buf_id = [&](uint32_t tgt) -> uint32_t {
        if (tgt == kGlArrayBuffer) return _bound_array_buf;
        if (tgt == kGlElemArrayBuf) return _bound_elem_buf;
        if (tgt == kGlPixelUnpackBuffer) return _bound_pixel_unpack_buf;
        if (tgt == kGlPixelPackBuffer) return _bound_pixel_pack_buf;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
        if (_is_hw && _hw) {
            auto it = _hw->bound_target_buf.find(tgt);
            return (it != _hw->bound_target_buf.end()) ? it->second : 0u;
        }
#endif
        return 0u;
    };
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        const uint32_t bid = target_buf_id(target);
        if (bid == 0 || _hw->buffers.find(bid) == _hw->buffers.end()) {
            if (_sw_error == kGlNoError) _sw_error = kGlInvalidOperation;
            return;
        }
        HwScope scope(this, _hw.get());
        if (scope.active) {
            _hw->gl.BufferData(target, static_cast<GLsizeiptr>(len), data, usage);
            _hw->buffer_sizes[bid] = len;
        }
        return;
    }
#endif
    (void)usage;
    const uint32_t id = target_buf_id(target);
    auto it = _buffers.find(id);
    if (it == _buffers.end()) {
        if (_sw_error == kGlNoError) _sw_error = kGlInvalidOperation;
        return;
    }
    if (data && len > 0) it->second.data.assign(data, data + len);
    else if (len > 0) it->second.data.assign(len, 0);
    else it->second.data.clear();
}

void WebGLContext::buffer_sub_data(uint32_t target, int64_t offset, const uint8_t* data, size_t len) {
    if (offset < 0) {
        if (_sw_error == kGlNoError) _sw_error = kGlInvalidValue;
        return;
    }
    if (!data || len == 0) return;
    auto target_buf_id = [&](uint32_t tgt) -> uint32_t {
        if (tgt == kGlArrayBuffer) return _bound_array_buf;
        if (tgt == kGlElemArrayBuf) return _bound_elem_buf;
        if (tgt == kGlPixelUnpackBuffer) return _bound_pixel_unpack_buf;
        if (tgt == kGlPixelPackBuffer) return _bound_pixel_pack_buf;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
        if (_is_hw && _hw) {
            auto it = _hw->bound_target_buf.find(tgt);
            return (it != _hw->bound_target_buf.end()) ? it->second : 0u;
        }
#endif
        return 0u;
    };
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        const uint32_t bid = target_buf_id(target);
        auto sit = _hw->buffer_sizes.find(bid);
        const uint64_t bsz = (sit != _hw->buffer_sizes.end()) ? static_cast<uint64_t>(sit->second) : 0ULL;
        const uint64_t off64 = static_cast<uint64_t>(offset);
        const uint64_t len64 = static_cast<uint64_t>(len);
        if (bid == 0 || len64 > bsz || off64 > bsz - len64) {
            if (_sw_error == kGlNoError) _sw_error = (bid == 0) ? kGlInvalidOperation : kGlInvalidValue;
            return;
        }
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.BufferSubData) {
            _hw->gl.BufferSubData(target, static_cast<GLintptr>(offset), static_cast<GLsizeiptr>(len), data);
        }
        return;
    }
#endif
    const uint32_t id = target_buf_id(target);
    auto it = _buffers.find(id);
    if (it == _buffers.end()) {
        if (_sw_error == kGlNoError) _sw_error = kGlInvalidOperation;
        return;
    }
    const uint64_t bsz = static_cast<uint64_t>(it->second.data.size());
    const uint64_t off64 = static_cast<uint64_t>(offset);
    const uint64_t len64 = static_cast<uint64_t>(len);
    if (len64 > bsz || off64 > bsz - len64) {
        if (_sw_error == kGlNoError) _sw_error = kGlInvalidValue;
        return;
    }
    std::memcpy(it->second.data.data() + static_cast<size_t>(off64), data, len);
}

void WebGLContext::bind_buffer_base(uint32_t target, uint32_t index, uint32_t buffer) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        _hw->bound_target_buf[target] = buffer;
        GLuint gl_id = _hw->lookup(_hw->buffers, buffer);
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.BindBufferBase) _hw->gl.BindBufferBase(target, index, gl_id);
        return;
    }
#endif
    (void)target; (void)index; (void)buffer;
}

void WebGLContext::bind_buffer_range(uint32_t target, uint32_t index, uint32_t buffer, int64_t offset, int64_t size) {
    if (offset < 0 || size < 0) {
        if (_sw_error == kGlNoError) _sw_error = kGlInvalidValue;
        return;
    }
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        _hw->bound_target_buf[target] = buffer;
        GLuint gl_id = _hw->lookup(_hw->buffers, buffer);
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.BindBufferRange) {
            _hw->gl.BindBufferRange(target, index, gl_id, static_cast<GLintptr>(offset), static_cast<GLsizeiptr>(size));
        }
        return;
    }
#endif
    (void)target; (void)index; (void)buffer; (void)offset; (void)size;
}

void WebGLContext::copy_buffer_sub_data(uint32_t read_target, uint32_t write_target,
                                        int64_t read_offset, int64_t write_offset, int64_t size) {
    if (read_offset < 0 || write_offset < 0 || size < 0) {
        if (_sw_error == kGlNoError) _sw_error = kGlInvalidValue;
        return;
    }
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        auto lookup_tgt = [&](uint32_t tgt) -> uint32_t {
            if (tgt == kGlArrayBuffer) return _bound_array_buf;
            if (tgt == kGlElemArrayBuf) return _bound_elem_buf;
            if (tgt == kGlPixelUnpackBuffer) return _bound_pixel_unpack_buf;
            if (tgt == kGlPixelPackBuffer) return _bound_pixel_pack_buf;
            auto it = _hw->bound_target_buf.find(tgt);
            return (it != _hw->bound_target_buf.end()) ? it->second : 0u;
        };
        const uint32_t rbid = lookup_tgt(read_target);
        const uint32_t wbid = lookup_tgt(write_target);
        auto rit = _hw->buffer_sizes.find(rbid);
        auto wit = _hw->buffer_sizes.find(wbid);
        const uint64_t rsz = (rit != _hw->buffer_sizes.end()) ? static_cast<uint64_t>(rit->second) : 0ULL;
        const uint64_t wsz = (wit != _hw->buffer_sizes.end()) ? static_cast<uint64_t>(wit->second) : 0ULL;
        const uint64_t sz64 = static_cast<uint64_t>(size);
        if (rbid == 0 || wbid == 0 ||
            sz64 > rsz || static_cast<uint64_t>(read_offset) > rsz - sz64 ||
            sz64 > wsz || static_cast<uint64_t>(write_offset) > wsz - sz64) {
            if (_sw_error == kGlNoError) _sw_error = (rbid == 0 || wbid == 0) ? kGlInvalidOperation : kGlInvalidValue;
            return;
        }
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.CopyBufferSubData) {
            _hw->gl.CopyBufferSubData(read_target, write_target,
                                      static_cast<GLintptr>(read_offset),
                                      static_cast<GLintptr>(write_offset),
                                      static_cast<GLsizeiptr>(size));
        }
        return;
    }
#endif
    (void)read_target; (void)write_target; (void)read_offset; (void)write_offset; (void)size;
}

uint32_t WebGLContext::create_vertex_array() {
    uint32_t id = _next_id++;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.GenVertexArrays) {
            GLuint gl_id = 0;
            _hw->gl.GenVertexArrays(1, &gl_id);
            _hw->vaos[id] = gl_id;
        }
        return id;
    }
#endif
    return id;
}

void WebGLContext::delete_vertex_array(uint32_t id) {
    const bool was_bound = (_bound_vao == id);
    if (was_bound) _bound_vao = 0;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        if (id != 0) {
            _hw->vao_elem_buf.erase(id);
            _hw->vao_attribs.erase(id);
        }
        if (was_bound) {
            auto eit = _hw->vao_elem_buf.find(0u);
            _bound_elem_buf = (eit != _hw->vao_elem_buf.end()) ? eit->second : 0u;
            _hw->cur_elem_buf = _hw->lookup(_hw->buffers, _bound_elem_buf);
        }
        auto it = _hw->vaos.find(id);
        if (it != _hw->vaos.end()) {
            GLuint gl_id = it->second;
            _hw->vaos.erase(it);
            if (_hw->cur_vao == gl_id) _hw->cur_vao = _hw->default_vao;
            HwScope scope(this, _hw.get());
            if (scope.active && _hw->gl.DeleteVertexArrays && gl_id) _hw->gl.DeleteVertexArrays(1, &gl_id);
        }
        return;
    }
#endif
}

void WebGLContext::bind_vertex_array(uint32_t id) {
    _bound_vao = id;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        auto eit = _hw->vao_elem_buf.find(id);
        _bound_elem_buf = (eit != _hw->vao_elem_buf.end()) ? eit->second : 0u;
        _hw->cur_elem_buf = _hw->lookup(_hw->buffers, _bound_elem_buf);
        GLuint gl_id = _hw->resolve_vao(id);
        _hw->cur_vao = gl_id;
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.BindVertexArray) _hw->gl.BindVertexArray(gl_id);
        return;
    }
#endif
}

// ============================================================================
// Shaders & Programs
// ============================================================================

uint32_t WebGLContext::create_shader(uint32_t type) {
    uint32_t id = _next_id++;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active) {
            GLuint gl_id = _hw->gl.CreateShader(type);
            _hw->shaders[id] = gl_id;
            _hw->shader_types[id] = type;
        }
        return id;
    }
#endif
    Shader s;
    s.type = type;
    _shaders[id] = std::move(s);
    return id;
}

void WebGLContext::delete_shader(uint32_t id) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        auto it = _hw->shaders.find(id);
        if (it != _hw->shaders.end()) {
            GLuint gl_id = it->second;
            _hw->shaders.erase(it);
            _hw->shader_types.erase(id);
            HwScope scope(this, _hw.get());
            if (scope.active && _hw->gl.DeleteShader && gl_id) _hw->gl.DeleteShader(gl_id);
        }
        return;
    }
#endif
    _shaders.erase(id);
}

void WebGLContext::shader_source(uint32_t id, std::string_view src) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        GLuint gl_id = _hw->lookup(_hw->shaders, id);
        if (!gl_id) return;
        bool is_vs = (_hw->shader_types[id] == kGlVertexShader);
        std::string processed = _hw->translate_to_desktop330
            ? glsl_es_to_desktop_330(src, is_vs)
            : sanitize_glsl_es_source(src, is_vs);
        const GLchar* ptr = processed.c_str();
        const GLint len = static_cast<GLint>(processed.size());
        HwScope scope(this, _hw.get());
        if (scope.active) _hw->gl.ShaderSource(gl_id, 1, &ptr, &len);
        return;
    }
#endif
    auto it = _shaders.find(id);
    if (it != _shaders.end()) it->second.source.assign(src.data(), src.size());
}

bool WebGLContext::compile_shader(uint32_t id) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        GLuint gl_id = _hw->lookup(_hw->shaders, id);
        if (!gl_id) return false;
        HwScope scope(this, _hw.get());
        if (!scope.active) return false;
        _hw->gl.CompileShader(gl_id);
        GLint ok = 0;
        _hw->gl.GetShaderiv(gl_id, kGlCompileStatus, &ok);
        return ok != 0;
    }
#endif
    auto it = _shaders.find(id);
    if (it == _shaders.end()) return false;
    it->second.compiled = !it->second.source.empty();
    return it->second.compiled;
}

int WebGLContext::get_shader_param(uint32_t id, uint32_t pname) const {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        GLuint gl_id = _hw->lookup(_hw->shaders, id);
        if (!gl_id) return 0;
        HwScope scope(this, _hw.get());
        if (!scope.active) return 0;
        GLint v = 0;
        _hw->gl.GetShaderiv(gl_id, pname, &v);
        return static_cast<int>(v);
    }
#endif
    auto it = _shaders.find(id);
    if (it == _shaders.end()) return 0;
    if (pname == kGlCompileStatus) return it->second.compiled ? 1 : 0;
    if (pname == kGlShaderType) return static_cast<int>(it->second.type);
    return 0;
}

std::string WebGLContext::get_shader_info_log(uint32_t id) const {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        GLuint gl_id = _hw->lookup(_hw->shaders, id);
        if (!gl_id) return "";
        HwScope scope(this, _hw.get());
        if (!scope.active) return "";
        GLint len = 0;
        _hw->gl.GetShaderiv(gl_id, kGlInfoLogLength, &len);
        if (len <= 1) return "";
        std::string log(static_cast<size_t>(len), '\0');
        GLsizei written = 0;
        _hw->gl.GetShaderInfoLog(gl_id, len, &written, log.data());
        log.resize(static_cast<size_t>(std::max(0, static_cast<int>(written))));
        return log;
    }
#endif
    (void)id;
    return "";
}

WebGLShaderPrecisionFormat WebGLContext::get_shader_precision_format(uint32_t shader_type,
                                                                     uint32_t precision_type) const {
    WebGLShaderPrecisionFormat fmt;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.GetShaderPrecisionFormat) {
            GLint range[2] = {0, 0};
            GLint prec = 0;
            _hw->gl.GetShaderPrecisionFormat(shader_type, precision_type, range, &prec);
            if (range[0] != 0 || range[1] != 0 || prec != 0) {
                fmt.range_min = static_cast<int>(range[0]);
                fmt.range_max = static_cast<int>(range[1]);
                fmt.precision = static_cast<int>(prec);
                return fmt;
            }
        }
    }
#else
    (void)shader_type;
#endif
    // Standard IEEE 754 float / 32-bit int precision defaults
    switch (precision_type) {
    case kGlHighFloat:
    case kGlMediumFloat:
    case kGlLowFloat:
        fmt.range_min = 127; fmt.range_max = 127; fmt.precision = 23;
        break;
    case kGlHighInt:
        fmt.range_min = 31; fmt.range_max = 30; fmt.precision = 0;
        break;
    case kGlMediumInt:
        fmt.range_min = 15; fmt.range_max = 14; fmt.precision = 0;
        break;
    case kGlLowInt:
    default:
        fmt.range_min = 8; fmt.range_max = 7; fmt.precision = 0;
        break;
    }
    return fmt;
}

uint32_t WebGLContext::create_program() {
    uint32_t id = _next_id++;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active) _hw->programs[id] = _hw->gl.CreateProgram();
        return id;
    }
#endif
    _programs[id] = Program{};
    return id;
}

void WebGLContext::delete_program(uint32_t prog) {
    if (_bound_program == prog) _bound_program = 0;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        auto it = _hw->programs.find(prog);
        if (it != _hw->programs.end()) {
            GLuint gl_id = it->second;
            _hw->programs.erase(it);
            if (_hw->cur_program == gl_id) _hw->cur_program = 0;
            HwScope scope(this, _hw.get());
            if (scope.active && _hw->gl.DeleteProgram && gl_id) _hw->gl.DeleteProgram(gl_id);
        }
        return;
    }
#endif
    _programs.erase(prog);
}

void WebGLContext::attach_shader(uint32_t prog, uint32_t shader) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        GLuint gp = _hw->lookup(_hw->programs, prog);
        GLuint gs = _hw->lookup(_hw->shaders, shader);
        if (!gp || !gs) return;
        HwScope scope(this, _hw.get());
        if (scope.active) _hw->gl.AttachShader(gp, gs);
        return;
    }
#endif
    auto pit = _programs.find(prog);
    auto sit = _shaders.find(shader);
    if (pit == _programs.end() || sit == _shaders.end()) return;
    if (sit->second.type == kGlVertexShader) pit->second.vs = shader;
    else if (sit->second.type == kGlFragmentShader) pit->second.fs = shader;
}

void WebGLContext::detach_shader(uint32_t prog, uint32_t shader) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        GLuint gp = _hw->lookup(_hw->programs, prog);
        GLuint gs = _hw->lookup(_hw->shaders, shader);
        if (!gp || !gs) return;
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.DetachShader) _hw->gl.DetachShader(gp, gs);
        return;
    }
#endif
    auto pit = _programs.find(prog);
    if (pit == _programs.end()) return;
    if (pit->second.vs == shader) pit->second.vs = 0;
    if (pit->second.fs == shader) pit->second.fs = 0;
}

bool WebGLContext::link_program(uint32_t prog) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        GLuint gp = _hw->lookup(_hw->programs, prog);
        if (!gp) return false;
        HwScope scope(this, _hw.get());
        if (!scope.active) return false;
        _hw->gl.LinkProgram(gp);
        GLint ok = 0;
        _hw->gl.GetProgramiv(gp, kGlLinkStatus, &ok);
        return ok != 0;
    }
#endif
    auto pit = _programs.find(prog);
    if (pit == _programs.end()) return false;
    Program& p = pit->second;
    p.attribs.clear();
    p.uniforms.clear();
    p.pos_attr = p.color_attr = p.uv_attr = -1;
    p.mat_uni = p.color_uni = p.tex_uni = -1;
    p.has_const_color = false;

    std::string vs_src, fs_src;
    if (auto it = _shaders.find(p.vs); it != _shaders.end()) vs_src = it->second.source;
    if (auto it = _shaders.find(p.fs); it != _shaders.end()) fs_src = it->second.source;

    std::vector<std::pair<std::string, std::string>> attrs, unis;
    parse_glsl_decls(vs_src, "attribute", attrs);
    parse_glsl_decls(vs_src, "in", attrs);
    parse_glsl_decls(vs_src, "uniform", unis);
    parse_glsl_decls(fs_src, "uniform", unis);

    for (size_t i = 0; i < attrs.size() && i < 16; ++i) {
        const std::string& nm = attrs[i].second;
        std::string lo = ascii_lower(nm);
        int loc = static_cast<int>(p.attribs.size());
        p.attribs.push_back(nm);
        if (lo.find("col") != std::string::npos || lo.find("rgba") != std::string::npos) {
            if (p.color_attr < 0) p.color_attr = loc;
        } else if (lo.find("tex") != std::string::npos || lo.find("uv") != std::string::npos) {
            if (p.uv_attr < 0) p.uv_attr = loc;
        } else if (lo.find("pos") != std::string::npos || p.pos_attr < 0) {
            if (p.pos_attr < 0) p.pos_attr = loc;
        }
    }
    if (p.pos_attr < 0 && !p.attribs.empty()) p.pos_attr = 0;

    for (const auto& u : unis) {
        UniformSlot slot;
        slot.glsl_type = u.first;
        slot.name = u.second;
        slot.is_mat4 = (u.first == "mat4");
        std::string lo = ascii_lower(u.second);
        int loc = static_cast<int>(p.uniforms.size());
        if (slot.is_mat4 && p.mat_uni < 0) p.mat_uni = loc;
        if (u.first == "sampler2D" && p.tex_uni < 0) p.tex_uni = loc;
        if ((u.first == "vec4" || u.first == "vec3") &&
            (lo.find("col") != std::string::npos || p.color_uni < 0)) {
            slot.is_color = true;
            if (p.color_uni < 0) p.color_uni = loc;
        }
        p.uniforms.push_back(std::move(slot));
    }

    p.has_const_color = parse_const_frag_color(fs_src, p.const_color);
    p.linked = true;
    return true;
}

void WebGLContext::validate_program(uint32_t prog) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        GLuint gp = _hw->lookup(_hw->programs, prog);
        if (!gp) return;
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.ValidateProgram) _hw->gl.ValidateProgram(gp);
    }
#else
    (void)prog;
#endif
}

void WebGLContext::use_program(uint32_t prog) {
    _bound_program = prog;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        GLuint gp = _hw->lookup(_hw->programs, prog);
        _hw->cur_program = gp;
        HwScope scope(this, _hw.get());
        if (scope.active) _hw->gl.UseProgram(gp);
    }
#endif
}

int WebGLContext::get_program_param(uint32_t prog, uint32_t pname) const {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        GLuint gp = _hw->lookup(_hw->programs, prog);
        if (!gp) return 0;
        HwScope scope(this, _hw.get());
        if (!scope.active) return 0;
        GLint v = 0;
        _hw->gl.GetProgramiv(gp, pname, &v);
        return static_cast<int>(v);
    }
#endif
    auto it = _programs.find(prog);
    if (it == _programs.end()) return 0;
    if (pname == kGlLinkStatus || pname == kGlValidateStatus) return it->second.linked ? 1 : 0;
    if (pname == kGlActiveAttributes) return static_cast<int>(it->second.attribs.size());
    if (pname == kGlActiveUniforms) return static_cast<int>(it->second.uniforms.size());
    if (pname == kGlAttachedShaders) return (it->second.vs ? 1 : 0) + (it->second.fs ? 1 : 0);
    return 0;
}

std::string WebGLContext::get_program_info_log(uint32_t prog) const {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        GLuint gp = _hw->lookup(_hw->programs, prog);
        if (!gp) return "";
        HwScope scope(this, _hw.get());
        if (!scope.active) return "";
        GLint len = 0;
        _hw->gl.GetProgramiv(gp, kGlInfoLogLength, &len);
        if (len <= 1) return "";
        std::string log(static_cast<size_t>(len), '\0');
        GLsizei written = 0;
        _hw->gl.GetProgramInfoLog(gp, len, &written, log.data());
        log.resize(static_cast<size_t>(std::max(0, static_cast<int>(written))));
        return log;
    }
#endif
    (void)prog;
    return "";
}

void WebGLContext::bind_attrib_location(uint32_t prog, uint32_t index, std::string_view name) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        GLuint gp = _hw->lookup(_hw->programs, prog);
        if (!gp) return;
        std::string cname(name);
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.BindAttribLocation) _hw->gl.BindAttribLocation(gp, index, cname.c_str());
    }
#else
    (void)prog; (void)index; (void)name;
#endif
}

int WebGLContext::get_attrib_location(uint32_t prog, std::string_view name) const {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        GLuint gp = _hw->lookup(_hw->programs, prog);
        if (!gp) return -1;
        std::string cname(name);
        HwScope scope(this, _hw.get());
        if (!scope.active) return -1;
        return static_cast<int>(_hw->gl.GetAttribLocation(gp, cname.c_str()));
    }
#endif
    auto it = _programs.find(prog);
    if (it == _programs.end()) return -1;
    for (size_t i = 0; i < it->second.attribs.size(); ++i) {
        if (it->second.attribs[i] == name) return static_cast<int>(i);
    }
    return -1;
}

int WebGLContext::get_uniform_location(uint32_t prog, std::string_view name) const {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        GLuint gp = _hw->lookup(_hw->programs, prog);
        if (!gp) return -1;
        std::string cname(name);
        HwScope scope(this, _hw.get());
        if (!scope.active) return -1;
        return static_cast<int>(_hw->gl.GetUniformLocation(gp, cname.c_str()));
    }
#endif
    auto it = _programs.find(prog);
    if (it == _programs.end()) return -1;
    for (size_t i = 0; i < it->second.uniforms.size(); ++i) {
        if (it->second.uniforms[i].name == name) return static_cast<int>(i);
    }
    return -1;
}

bool WebGLContext::get_active_attrib(uint32_t prog, uint32_t index, WebGLActiveInfo& out) const {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        GLuint gp = _hw->lookup(_hw->programs, prog);
        if (!gp) return false;
        HwScope scope(this, _hw.get());
        if (!scope.active || !_hw->gl.GetActiveAttrib) return false;
        GLint count = 0;
        _hw->gl.GetProgramiv(gp, kGlActiveAttributes, &count);
        if (static_cast<GLint>(index) >= count) return false;
        char buf[512] = {};
        GLsizei len = 0;
        GLint sz = 0;
        GLenum typ = 0;
        _hw->gl.GetActiveAttrib(gp, index, static_cast<GLsizei>(sizeof(buf)), &len, &sz, &typ, buf);
        out.name.assign(buf, static_cast<size_t>(std::max(0, static_cast<int>(len))));
        out.size = static_cast<int>(sz);
        out.type = typ;
        return true;
    }
#endif
    auto it = _programs.find(prog);
    if (it == _programs.end() || index >= it->second.attribs.size()) return false;
    out.name = it->second.attribs[index];
    out.size = 1;
    out.type = 0x8B52u; // GL_FLOAT_VEC4
    return true;
}

bool WebGLContext::get_active_uniform(uint32_t prog, uint32_t index, WebGLActiveInfo& out) const {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        GLuint gp = _hw->lookup(_hw->programs, prog);
        if (!gp) return false;
        HwScope scope(this, _hw.get());
        if (!scope.active || !_hw->gl.GetActiveUniform) return false;
        GLint count = 0;
        _hw->gl.GetProgramiv(gp, kGlActiveUniforms, &count);
        if (static_cast<GLint>(index) >= count) return false;
        char buf[512] = {};
        GLsizei len = 0;
        GLint sz = 0;
        GLenum typ = 0;
        _hw->gl.GetActiveUniform(gp, index, static_cast<GLsizei>(sizeof(buf)), &len, &sz, &typ, buf);
        out.name.assign(buf, static_cast<size_t>(std::max(0, static_cast<int>(len))));
        out.size = static_cast<int>(sz);
        out.type = typ;
        return true;
    }
#endif
    auto it = _programs.find(prog);
    if (it == _programs.end() || index >= it->second.uniforms.size()) return false;
    out.name = it->second.uniforms[index].name;
    out.size = 1;
    out.type = it->second.uniforms[index].is_mat4 ? 0x8B5Cu : 0x8B52u;
    return true;
}

uint32_t WebGLContext::get_uniform_block_index(uint32_t prog, std::string_view name) const {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        GLuint gp = _hw->lookup(_hw->programs, prog);
        if (!gp) return kGlInvalidIndex;
        std::string cname(name);
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.GetUniformBlockIndex) {
            return _hw->gl.GetUniformBlockIndex(gp, cname.c_str());
        }
    }
#else
    (void)prog; (void)name;
#endif
    return kGlInvalidIndex;
}

void WebGLContext::uniform_block_binding(uint32_t prog, uint32_t block_index, uint32_t binding_point) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        GLuint gp = _hw->lookup(_hw->programs, prog);
        if (!gp || block_index == kGlInvalidIndex) return;
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.UniformBlockBinding) {
            _hw->gl.UniformBlockBinding(gp, block_index, binding_point);
        }
    }
#else
    (void)prog; (void)block_index; (void)binding_point;
#endif
}

int WebGLContext::get_active_uniform_block_param(uint32_t prog, uint32_t block_index, uint32_t pname) const {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        GLuint gp = _hw->lookup(_hw->programs, prog);
        if (!gp || block_index == kGlInvalidIndex) return 0;
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.GetActiveUniformBlockiv) {
            GLint v = 0;
            _hw->gl.GetActiveUniformBlockiv(gp, block_index, pname, &v);
            return static_cast<int>(v);
        }
    }
#else
    (void)prog; (void)block_index; (void)pname;
#endif
    return 0;
}

// ============================================================================
// Vertex Attributes
// ============================================================================

void WebGLContext::enable_vertex_attrib_array(int loc) {
    if (loc < 0) return;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        _hw->vao_attribs[_bound_vao][static_cast<uint32_t>(loc)].enabled = true;
        HwScope scope(this, _hw.get());
        if (scope.active) _hw->gl.EnableVertexAttribArray(static_cast<GLuint>(loc));
        return;
    }
#endif
    if (loc < 16) _attribs[static_cast<size_t>(loc)].enabled = true;
}

void WebGLContext::disable_vertex_attrib_array(int loc) {
    if (loc < 0) return;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        _hw->vao_attribs[_bound_vao][static_cast<uint32_t>(loc)].enabled = false;
        HwScope scope(this, _hw.get());
        if (scope.active) _hw->gl.DisableVertexAttribArray(static_cast<GLuint>(loc));
        return;
    }
#endif
    if (loc < 16) _attribs[static_cast<size_t>(loc)].enabled = false;
}

void WebGLContext::vertex_attrib_pointer(int loc, int size, uint32_t type, bool normalized, int stride, int offset) {
    if (loc < 0 || stride < 0 || offset < 0) {
        if (_sw_error == kGlNoError) _sw_error = kGlInvalidValue;
        return;
    }
    if (_bound_array_buf == 0 && offset != 0) {
        if (_sw_error == kGlNoError) _sw_error = kGlInvalidOperation;
        return;
    }
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        if (_bound_array_buf == 0) {
            if (_sw_error == kGlNoError) _sw_error = kGlInvalidOperation;
            return;
        }
        const uint32_t norm_type = (type == kGlHalfFloatOes && _hw->has_es3) ? kGlHalfFloat : type;
        auto& attr = _hw->vao_attribs[_bound_vao][static_cast<uint32_t>(loc)];
        attr.buffer_id = _bound_array_buf;
        attr.size = size;
        attr.type = norm_type;
        attr.stride = stride;
        attr.offset = offset;
        HwScope scope(this, _hw.get());
        if (scope.active) {
            _hw->gl.VertexAttribPointer(static_cast<GLuint>(loc), size, norm_type, normalized ? 1 : 0, stride,
                                        reinterpret_cast<const void*>(static_cast<uintptr_t>(offset)));
        }
        return;
    }
#endif
    if (loc >= 16) return;
    auto& a = _attribs[static_cast<size_t>(loc)];
    a.buffer_id = _bound_array_buf;
    a.size = std::clamp(size, 1, 4);
    a.type = type;
    a.normalized = normalized;
    a.stride = stride;
    a.offset = offset;
}

void WebGLContext::vertex_attrib_i_pointer(int loc, int size, uint32_t type, int stride, int offset) {
    if (loc < 0 || stride < 0 || offset < 0) {
        if (_sw_error == kGlNoError) _sw_error = kGlInvalidValue;
        return;
    }
    if (_bound_array_buf == 0) {
        if (_sw_error == kGlNoError) _sw_error = kGlInvalidOperation;
        return;
    }
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        auto& attr = _hw->vao_attribs[_bound_vao][static_cast<uint32_t>(loc)];
        attr.buffer_id = _bound_array_buf;
        attr.size = size;
        attr.type = type;
        attr.stride = stride;
        attr.offset = offset;
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.VertexAttribIPointer) {
            _hw->gl.VertexAttribIPointer(static_cast<GLuint>(loc), size, type, stride,
                                         reinterpret_cast<const void*>(static_cast<uintptr_t>(offset)));
        }
        return;
    }
#endif
    vertex_attrib_pointer(loc, size, type, false, stride, offset);
}

void WebGLContext::vertex_attrib_divisor(int loc, uint32_t divisor) {
    if (loc < 0) return;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        _hw->vao_attribs[_bound_vao][static_cast<uint32_t>(loc)].divisor = divisor;
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.VertexAttribDivisor) {
            _hw->gl.VertexAttribDivisor(static_cast<GLuint>(loc), divisor);
        }
    }
#else
    (void)divisor;
#endif
}

void WebGLContext::vertex_attrib_f(int loc, int count, float x, float y, float z, float w) {
    if (loc < 0) return;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (!scope.active) return;
        GLuint idx = static_cast<GLuint>(loc);
        if (count <= 1 && _hw->gl.VertexAttrib1f) _hw->gl.VertexAttrib1f(idx, x);
        else if (count == 2 && _hw->gl.VertexAttrib2f) _hw->gl.VertexAttrib2f(idx, x, y);
        else if (count == 3 && _hw->gl.VertexAttrib3f) _hw->gl.VertexAttrib3f(idx, x, y, z);
        else if (_hw->gl.VertexAttrib4f) _hw->gl.VertexAttrib4f(idx, x, y, z, w);
    }
#else
    (void)count; (void)x; (void)y; (void)z; (void)w;
#endif
}

// ============================================================================
// Uniforms
// ============================================================================

void WebGLContext::uniform_f(int loc, int count, float x, float y, float z, float w) {
    if (loc < 0) return;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (!scope.active) return;
        if (count <= 1) _hw->gl.Uniform1f(loc, x);
        else if (count == 2) _hw->gl.Uniform2f(loc, x, y);
        else if (count == 3) _hw->gl.Uniform3f(loc, x, y, z);
        else _hw->gl.Uniform4f(loc, x, y, z, w);
        return;
    }
#endif
    auto pit = _programs.find(_bound_program);
    if (pit == _programs.end() || static_cast<size_t>(loc) >= pit->second.uniforms.size()) return;
    auto& u = pit->second.uniforms[static_cast<size_t>(loc)];
    u.vec[0] = x;
    u.vec[1] = (count >= 2) ? y : 0.0f;
    u.vec[2] = (count >= 3) ? z : 0.0f;
    u.vec[3] = (count >= 4) ? w : 1.0f;
    u.is_set = true;
}

void WebGLContext::uniform_fv(int loc, int comps, const float* data, size_t count) {
    if (loc < 0 || !data || count == 0) return;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (!scope.active) return;
        GLsizei n = static_cast<GLsizei>(count);
        if (comps <= 1) _hw->gl.Uniform1fv(loc, n, data);
        else if (comps == 2) _hw->gl.Uniform2fv(loc, n, data);
        else if (comps == 3) _hw->gl.Uniform3fv(loc, n, data);
        else _hw->gl.Uniform4fv(loc, n, data);
        return;
    }
#endif
    uniform_f(loc, comps, data[0], comps >= 2 ? data[1] : 0.0f,
              comps >= 3 ? data[2] : 0.0f, comps >= 4 ? data[3] : 1.0f);
}

void WebGLContext::uniform_i(int loc, int v) {
    uniform_i(loc, 1, v, 0, 0, 0);
}

void WebGLContext::uniform_i(int loc, int count, int x, int y, int z, int w) {
    if (loc < 0) return;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (!scope.active) return;
        if (count <= 1) _hw->gl.Uniform1i(loc, x);
        else if (count == 2) _hw->gl.Uniform2i(loc, x, y);
        else if (count == 3) _hw->gl.Uniform3i(loc, x, y, z);
        else _hw->gl.Uniform4i(loc, x, y, z, w);
        return;
    }
#endif
    (void)count; (void)y; (void)z; (void)w;
    auto pit = _programs.find(_bound_program);
    if (pit == _programs.end() || static_cast<size_t>(loc) >= pit->second.uniforms.size()) return;
    pit->second.uniforms[static_cast<size_t>(loc)].ival = x;
    pit->second.uniforms[static_cast<size_t>(loc)].is_set = true;
}

void WebGLContext::uniform_iv(int loc, int comps, const int32_t* data, size_t count) {
    if (loc < 0 || !data || count == 0) return;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (!scope.active) return;
        GLsizei n = static_cast<GLsizei>(count);
        if (comps <= 1) _hw->gl.Uniform1iv(loc, n, data);
        else if (comps == 2) _hw->gl.Uniform2iv(loc, n, data);
        else if (comps == 3) _hw->gl.Uniform3iv(loc, n, data);
        else _hw->gl.Uniform4iv(loc, n, data);
        return;
    }
#endif
    (void)comps;
    uniform_i(loc, data[0]);
}

void WebGLContext::uniform_uiv(int loc, int comps, const uint32_t* data, size_t count) {
    if (loc < 0 || !data || count == 0) return;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (!scope.active) return;
        GLsizei n = static_cast<GLsizei>(count);
        if (comps <= 1 && _hw->gl.Uniform1uiv) _hw->gl.Uniform1uiv(loc, n, data);
        else if (comps == 2 && _hw->gl.Uniform2uiv) _hw->gl.Uniform2uiv(loc, n, data);
        else if (comps == 3 && _hw->gl.Uniform3uiv) _hw->gl.Uniform3uiv(loc, n, data);
        else if (_hw->gl.Uniform4uiv) _hw->gl.Uniform4uiv(loc, n, data);
        return;
    }
#endif
    (void)comps;
}

void WebGLContext::uniform_mat4(int loc, const float m[16], bool transpose) {
    uniform_mat(loc, 4, 4, m, 1, transpose);
}

void WebGLContext::uniform_mat(int loc, int cols, int rows, const float* data, size_t mat_count, bool transpose) {
    if (loc < 0 || !data || mat_count == 0) return;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (!scope.active) return;
        std::vector<float> tmp;
        const float* ptr = data;
        GLboolean gl_tr = transpose ? 1 : 0;
        if (transpose && !_hw->has_es3) {
            transpose_matrices(cols, rows, data, mat_count, tmp);
            ptr = tmp.data();
            gl_tr = 0;
        }
        GLsizei n = static_cast<GLsizei>(mat_count);
        auto& g = _hw->gl;
        if (cols == 2 && rows == 2 && g.UniformMatrix2fv) g.UniformMatrix2fv(loc, n, gl_tr, ptr);
        else if (cols == 3 && rows == 3 && g.UniformMatrix3fv) g.UniformMatrix3fv(loc, n, gl_tr, ptr);
        else if (cols == 4 && rows == 4 && g.UniformMatrix4fv) g.UniformMatrix4fv(loc, n, gl_tr, ptr);
        else if (cols == 2 && rows == 3 && g.UniformMatrix2x3fv) g.UniformMatrix2x3fv(loc, n, gl_tr, ptr);
        else if (cols == 3 && rows == 2 && g.UniformMatrix3x2fv) g.UniformMatrix3x2fv(loc, n, gl_tr, ptr);
        else if (cols == 2 && rows == 4 && g.UniformMatrix2x4fv) g.UniformMatrix2x4fv(loc, n, gl_tr, ptr);
        else if (cols == 4 && rows == 2 && g.UniformMatrix4x2fv) g.UniformMatrix4x2fv(loc, n, gl_tr, ptr);
        else if (cols == 3 && rows == 4 && g.UniformMatrix3x4fv) g.UniformMatrix3x4fv(loc, n, gl_tr, ptr);
        else if (cols == 4 && rows == 3 && g.UniformMatrix4x3fv) g.UniformMatrix4x3fv(loc, n, gl_tr, ptr);
        return;
    }
#endif
    if (cols != 4 || rows != 4) return;
    auto pit = _programs.find(_bound_program);
    if (pit == _programs.end() || static_cast<size_t>(loc) >= pit->second.uniforms.size()) return;
    auto& u = pit->second.uniforms[static_cast<size_t>(loc)];
    if (!transpose) {
        std::memcpy(u.mat4, data, 16 * sizeof(float));
    } else {
        for (int r = 0; r < 4; ++r)
            for (int c = 0; c < 4; ++c)
                u.mat4[c * 4 + r] = data[r * 4 + c];
    }
    u.is_set = true;
}

// ============================================================================
// Textures, Samplers & PixelStore
// ============================================================================

uint32_t WebGLContext::create_texture() {
    uint32_t id = _next_id++;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active) {
            GLuint gl_id = 0;
            _hw->gl.GenTextures(1, &gl_id);
            _hw->textures[id] = gl_id;
        }
        return id;
    }
#endif
    _textures[id] = Texture{};
    return id;
}

void WebGLContext::delete_texture(uint32_t id) {
    if (_bound_texture == id) _bound_texture = 0;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        auto it = _hw->textures.find(id);
        if (it != _hw->textures.end()) {
            GLuint gl_id = it->second;
            _hw->textures.erase(it);
            if (_hw->cur_tex2d_unit0 == gl_id) _hw->cur_tex2d_unit0 = 0;
            HwScope scope(this, _hw.get());
            if (scope.active && gl_id) _hw->gl.DeleteTextures(1, &gl_id);
        }
        return;
    }
#endif
    _textures.erase(id);
}

void WebGLContext::bind_texture(uint32_t target, uint32_t id) {
    _bound_texture = id;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        GLuint gl_id = _hw->lookup(_hw->textures, id);
        if (target == kGlTexture2D && _active_tex_unit == 0) _hw->cur_tex2d_unit0 = gl_id;
        HwScope scope(this, _hw.get());
        if (scope.active) {
            _hw->gl.ActiveTexture(kGlTexture0 + _active_tex_unit);
            _hw->gl.BindTexture(target, gl_id);
        }
        return;
    }
#else
    (void)target;
#endif
}

void WebGLContext::active_texture(uint32_t texture) {
    if (texture >= kGlTexture0 && texture < kGlTexture0 + 64u) {
        _active_tex_unit = texture - kGlTexture0;
    }
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        _hw->active_tex_unit = _active_tex_unit;
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.ActiveTexture) _hw->gl.ActiveTexture(texture);
    }
#endif
}

void WebGLContext::pixel_store_i(uint32_t pname, int param) {
    switch (pname) {
    case kWebGlUnpackFlipY:
        _unpack_flip_y = (param != 0);
        return;
    case kWebGlUnpackPremulAlpha:
        _unpack_premultiply_alpha = (param != 0);
        return;
    case kWebGlUnpackColorspace:
        _unpack_colorspace_conv = param;
        return;
    case kGlUnpackAlignment:
        if (param == 1 || param == 2 || param == 4 || param == 8) _unpack_alignment = param;
        break;
    case kGlPackAlignment:
        if (param == 1 || param == 2 || param == 4 || param == 8) _pack_alignment = param;
        break;
    case 0x0D02u: _pack_row_length = std::max(0, param); break;   // GL_PACK_ROW_LENGTH
    case 0x0D03u: _pack_skip_rows = std::max(0, param); break;    // GL_PACK_SKIP_ROWS
    case 0x0D04u: _pack_skip_pixels = std::max(0, param); break;  // GL_PACK_SKIP_PIXELS
    case kGlUnpackRowLength:   _unpack_row_length = std::max(0, param); break;
    case kGlUnpackSkipRows:    _unpack_skip_rows = std::max(0, param); break;
    case kGlUnpackSkipPixels:  _unpack_skip_pixels = std::max(0, param); break;
    case kGlUnpackImageHeight: _unpack_image_height = std::max(0, param); break;
    case kGlUnpackSkipImages:  _unpack_skip_images = std::max(0, param); break;
    default:
        break;
    }
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.PixelStorei) {
            if (_hw->has_es3 || pname == kGlUnpackAlignment || pname == kGlPackAlignment) {
                _hw->gl.PixelStorei(pname, param);
            }
        }
    }
#endif
}

void WebGLContext::tex_image_2d(int w, int h, const uint8_t* rgba, size_t len) {
    tex_image_2d_full(kGlTexture2D, 0, kGlRgba, w, h, 0, kGlRgba, kGlUnsignedByte, rgba, len);
}

void WebGLContext::tex_image_2d_full(uint32_t target, int level, uint32_t internalformat, int w, int h, int border,
                                     uint32_t format, uint32_t type, const uint8_t* data, size_t len) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (!scope.active) return;
        auto& g = _hw->gl;
        g.ActiveTexture(kGlTexture0 + _active_tex_unit);

        normalize_tex_format(internalformat, format, type, _hw->has_es3);

        if (_bound_pixel_unpack_buf != 0) {
            auto pbit = _hw->buffer_sizes.find(_bound_pixel_unpack_buf);
            if (pbit == _hw->buffer_sizes.end()) {
                if (_sw_error == kGlNoError) _sw_error = kGlInvalidOperation;
                return;
            }
            uint64_t need = 0;
            if (!compute_pixel_transfer_bytes_2d(w, h, format, type, _unpack_alignment,
                                                 _unpack_row_length, _unpack_skip_rows, _unpack_skip_pixels, need)) {
                if (_sw_error == kGlNoError) _sw_error = kGlInvalidValue;
                return;
            }
            const uint64_t pbo_off = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(data));
            const uint64_t pbo_sz = static_cast<uint64_t>(pbit->second);
            if (need > pbo_sz || pbo_off > pbo_sz - need) {
                if (_sw_error == kGlNoError) _sw_error = kGlInvalidOperation;
                return;
            }
            g.TexImage2D(target, level, static_cast<GLint>(internalformat), w, h, border, format, type, data);
            return;
        }

        const uint8_t* src = (data && len == 0) ? nullptr : data;
        if (src) {
            uint64_t need = 0;
            if (w <= 0 || h <= 0 ||
                !compute_pixel_transfer_bytes_2d(w, h, format, type, _unpack_alignment,
                                                 _unpack_row_length, _unpack_skip_rows, _unpack_skip_pixels, need) ||
                static_cast<uint64_t>(len) < need) {
                if (_sw_error == kGlNoError) _sw_error = kGlInvalidOperation;
                return;
            }
        }
        std::vector<uint8_t> transformed;
        if (src && prepare_unpacked_pixels_2d(w, h, format, type, src, len,
                                              _unpack_flip_y, _unpack_premultiply_alpha,
                                              _unpack_alignment, _unpack_row_length,
                                              _unpack_skip_rows, _unpack_skip_pixels, transformed)) {
            g.PixelStorei(kGlUnpackAlignment, 1);
            if (_hw->has_es3) {
                g.PixelStorei(kGlUnpackRowLength, 0);
                g.PixelStorei(kGlUnpackSkipRows, 0);
                g.PixelStorei(kGlUnpackSkipPixels, 0);
            }
            g.TexImage2D(target, level, static_cast<GLint>(internalformat), w, h, border,
                         format, type, transformed.data());
            g.PixelStorei(kGlUnpackAlignment, _unpack_alignment);
            if (_hw->has_es3) {
                g.PixelStorei(kGlUnpackRowLength, _unpack_row_length);
                g.PixelStorei(kGlUnpackSkipRows, _unpack_skip_rows);
                g.PixelStorei(kGlUnpackSkipPixels, _unpack_skip_pixels);
            }
        } else {
            g.TexImage2D(target, level, static_cast<GLint>(internalformat), w, h, border, format, type, src);
        }
        return;
    }
#endif
    (void)target; (void)level; (void)internalformat; (void)border;
    auto it = _textures.find(_bound_texture);
    if (it == _textures.end() || w <= 0 || h <= 0 || w > 16384 || h > 16384) return;
    const uint64_t need64 = static_cast<uint64_t>(w) * static_cast<uint64_t>(h) * 4ULL;
    if (need64 > kMaxWebGlTexBytes || need64 > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) return;
    const size_t need = static_cast<size_t>(need64);
    it->second.w = w;
    it->second.h = h;
    it->second.rgba.assign(need, 255);
    if (data && len > 0) {
        std::vector<uint8_t> transformed;
        if (prepare_unpacked_pixels_2d(w, h, format, type, data, len,
                                       _unpack_flip_y, _unpack_premultiply_alpha,
                                       _unpack_alignment, _unpack_row_length,
                                       _unpack_skip_rows, _unpack_skip_pixels, transformed)) {
            std::memcpy(it->second.rgba.data(), transformed.data(), std::min(need, transformed.size()));
        } else {
            std::memcpy(it->second.rgba.data(), data, std::min(need, len));
        }
    }
}

void WebGLContext::tex_sub_image_2d(uint32_t target, int level, int xoff, int yoff, int w, int h,
                                    uint32_t format, uint32_t type, const uint8_t* data, size_t len) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (!scope.active || !_hw->gl.TexSubImage2D) return;
        auto& g = _hw->gl;
        g.ActiveTexture(kGlTexture0 + _active_tex_unit);

        if (type == kGlHalfFloatOes && _hw->has_es3) type = kGlHalfFloat;

        if (_bound_pixel_unpack_buf != 0) {
            auto pbit = _hw->buffer_sizes.find(_bound_pixel_unpack_buf);
            if (pbit == _hw->buffer_sizes.end()) {
                if (_sw_error == kGlNoError) _sw_error = kGlInvalidOperation;
                return;
            }
            uint64_t need = 0;
            if (!compute_pixel_transfer_bytes_2d(w, h, format, type, _unpack_alignment,
                                                 _unpack_row_length, _unpack_skip_rows, _unpack_skip_pixels, need)) {
                if (_sw_error == kGlNoError) _sw_error = kGlInvalidValue;
                return;
            }
            const uint64_t pbo_off = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(data));
            const uint64_t pbo_sz = static_cast<uint64_t>(pbit->second);
            if (need > pbo_sz || pbo_off > pbo_sz - need) {
                if (_sw_error == kGlNoError) _sw_error = kGlInvalidOperation;
                return;
            }
            g.TexSubImage2D(target, level, xoff, yoff, w, h, format, type, data);
            return;
        }
        if (!data || len == 0 || w <= 0 || h <= 0 || w > 16384 || h > 16384) return;
        {
            uint64_t need = 0;
            if (!compute_pixel_transfer_bytes_2d(w, h, format, type, _unpack_alignment,
                                                 _unpack_row_length, _unpack_skip_rows, _unpack_skip_pixels, need) ||
                static_cast<uint64_t>(len) < need) {
                if (_sw_error == kGlNoError) _sw_error = kGlInvalidOperation;
                return;
            }
        }

        std::vector<uint8_t> transformed;
        if (prepare_unpacked_pixels_2d(w, h, format, type, data, len,
                                       _unpack_flip_y, _unpack_premultiply_alpha,
                                       _unpack_alignment, _unpack_row_length,
                                       _unpack_skip_rows, _unpack_skip_pixels, transformed)) {
            g.PixelStorei(kGlUnpackAlignment, 1);
            if (_hw->has_es3) {
                g.PixelStorei(kGlUnpackRowLength, 0);
                g.PixelStorei(kGlUnpackSkipRows, 0);
                g.PixelStorei(kGlUnpackSkipPixels, 0);
            }
            g.TexSubImage2D(target, level, xoff, yoff, w, h, format, type, transformed.data());
            g.PixelStorei(kGlUnpackAlignment, _unpack_alignment);
            if (_hw->has_es3) {
                g.PixelStorei(kGlUnpackRowLength, _unpack_row_length);
                g.PixelStorei(kGlUnpackSkipRows, _unpack_skip_rows);
                g.PixelStorei(kGlUnpackSkipPixels, _unpack_skip_pixels);
            }
        } else {
            g.TexSubImage2D(target, level, xoff, yoff, w, h, format, type, data);
        }
        return;
    }
#endif
    (void)target; (void)level; (void)xoff; (void)yoff; (void)w; (void)h;
    (void)format; (void)type; (void)data; (void)len;
}

void WebGLContext::tex_storage_2d(uint32_t target, int levels, uint32_t internalformat, int w, int h) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.TexStorage2D) {
            _hw->gl.ActiveTexture(kGlTexture0 + _active_tex_unit);
            _hw->gl.TexStorage2D(target, levels, internalformat, w, h);
        }
    }
#else
    (void)target; (void)levels; (void)internalformat; (void)w; (void)h;
#endif
}

void WebGLContext::tex_storage_3d(uint32_t target, int levels, uint32_t internalformat, int w, int h, int depth) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.TexStorage3D) {
            _hw->gl.ActiveTexture(kGlTexture0 + _active_tex_unit);
            _hw->gl.TexStorage3D(target, levels, internalformat, w, h, depth);
        }
    }
#else
    (void)target; (void)levels; (void)internalformat; (void)w; (void)h; (void)depth;
#endif
}

void WebGLContext::tex_image_3d(uint32_t target, int level, uint32_t internalformat, int w, int h, int depth,
                                int border, uint32_t format, uint32_t type, const uint8_t* data, size_t len) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (!scope.active || !_hw->gl.TexImage3D) return;
        _hw->gl.ActiveTexture(kGlTexture0 + _active_tex_unit);
        normalize_tex_format(internalformat, format, type, _hw->has_es3);
        if (_bound_pixel_unpack_buf != 0) {
            auto pbit = _hw->buffer_sizes.find(_bound_pixel_unpack_buf);
            if (pbit == _hw->buffer_sizes.end()) {
                if (_sw_error == kGlNoError) _sw_error = kGlInvalidOperation;
                return;
            }
            uint64_t need = 0;
            if (!compute_pixel_transfer_bytes_3d(w, h, depth, format, type, _unpack_alignment,
                                                 _unpack_row_length, _unpack_image_height,
                                                 _unpack_skip_rows, _unpack_skip_pixels, _unpack_skip_images, need)) {
                if (_sw_error == kGlNoError) _sw_error = kGlInvalidValue;
                return;
            }
            const uint64_t pbo_off = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(data));
            const uint64_t pbo_sz = static_cast<uint64_t>(pbit->second);
            if (need > pbo_sz || pbo_off > pbo_sz - need) {
                if (_sw_error == kGlNoError) _sw_error = kGlInvalidOperation;
                return;
            }
            _hw->gl.TexImage3D(target, level, static_cast<GLint>(internalformat), w, h, depth, border, format, type, data);
            return;
        }
        const uint8_t* src = (data && len == 0) ? nullptr : data;
        if (src) {
            uint64_t need = 0;
            if (w <= 0 || h <= 0 || depth <= 0 ||
                !compute_pixel_transfer_bytes_3d(w, h, depth, format, type, _unpack_alignment,
                                                 _unpack_row_length, _unpack_image_height,
                                                 _unpack_skip_rows, _unpack_skip_pixels, _unpack_skip_images, need) ||
                static_cast<uint64_t>(len) < need) {
                if (_sw_error == kGlNoError) _sw_error = kGlInvalidOperation;
                return;
            }
        }
        _hw->gl.TexImage3D(target, level, static_cast<GLint>(internalformat), w, h, depth, border, format, type, src);
    }
#else
    (void)target; (void)level; (void)internalformat; (void)w; (void)h; (void)depth;
    (void)border; (void)format; (void)type; (void)data; (void)len;
#endif
}

void WebGLContext::tex_sub_image_3d(uint32_t target, int level, int xoff, int yoff, int zoff, int w, int h, int depth,
                                    uint32_t format, uint32_t type, const uint8_t* data, size_t len) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (!scope.active || !_hw->gl.TexSubImage3D) return;
        _hw->gl.ActiveTexture(kGlTexture0 + _active_tex_unit);
        if (type == kGlHalfFloatOes && _hw->has_es3) type = kGlHalfFloat;
        if (_bound_pixel_unpack_buf != 0) {
            auto pbit = _hw->buffer_sizes.find(_bound_pixel_unpack_buf);
            if (pbit == _hw->buffer_sizes.end()) {
                if (_sw_error == kGlNoError) _sw_error = kGlInvalidOperation;
                return;
            }
            uint64_t need = 0;
            if (!compute_pixel_transfer_bytes_3d(w, h, depth, format, type, _unpack_alignment,
                                                 _unpack_row_length, _unpack_image_height,
                                                 _unpack_skip_rows, _unpack_skip_pixels, _unpack_skip_images, need)) {
                if (_sw_error == kGlNoError) _sw_error = kGlInvalidValue;
                return;
            }
            const uint64_t pbo_off = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(data));
            const uint64_t pbo_sz = static_cast<uint64_t>(pbit->second);
            if (need > pbo_sz || pbo_off > pbo_sz - need) {
                if (_sw_error == kGlNoError) _sw_error = kGlInvalidOperation;
                return;
            }
            _hw->gl.TexSubImage3D(target, level, xoff, yoff, zoff, w, h, depth, format, type, data);
            return;
        }
        uint64_t need = 0;
        if (!data || len == 0 || w <= 0 || h <= 0 || depth <= 0 ||
            !compute_pixel_transfer_bytes_3d(w, h, depth, format, type, _unpack_alignment,
                                             _unpack_row_length, _unpack_image_height,
                                             _unpack_skip_rows, _unpack_skip_pixels, _unpack_skip_images, need) ||
            static_cast<uint64_t>(len) < need) {
            if (_sw_error == kGlNoError) _sw_error = kGlInvalidOperation;
            return;
        }
        _hw->gl.TexSubImage3D(target, level, xoff, yoff, zoff, w, h, depth, format, type, data);
    }
#else
    (void)target; (void)level; (void)xoff; (void)yoff; (void)zoff; (void)w; (void)h; (void)depth;
    (void)format; (void)type; (void)data; (void)len;
#endif
}

void WebGLContext::compressed_tex_image_2d(uint32_t target, int level, uint32_t internalformat, int w, int h,
                                           int border, const uint8_t* data, size_t len) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        if (w < 0 || h < 0 || w > 16384 || h > 16384 || static_cast<uint64_t>(len) > kMaxWebGlTexBytes) {
            if (_sw_error == kGlNoError) _sw_error = kGlInvalidValue;
            return;
        }
        if (_bound_pixel_unpack_buf != 0) {
            auto pbit = _hw->buffer_sizes.find(_bound_pixel_unpack_buf);
            if (pbit == _hw->buffer_sizes.end()) {
                if (_sw_error == kGlNoError) _sw_error = kGlInvalidOperation;
                return;
            }
            const uint64_t pbo_off = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(data));
            const uint64_t pbo_sz = static_cast<uint64_t>(pbit->second);
            if (static_cast<uint64_t>(len) > pbo_sz || pbo_off > pbo_sz - static_cast<uint64_t>(len)) {
                if (_sw_error == kGlNoError) _sw_error = kGlInvalidOperation;
                return;
            }
        }
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.CompressedTexImage2D) {
            _hw->gl.ActiveTexture(kGlTexture0 + _active_tex_unit);
            _hw->gl.CompressedTexImage2D(target, level, internalformat, w, h, border, static_cast<GLsizei>(len), data);
        }
    }
#else
    (void)target; (void)level; (void)internalformat; (void)w; (void)h; (void)border; (void)data; (void)len;
#endif
}

void WebGLContext::copy_tex_image_2d(uint32_t target, int level, uint32_t internalformat,
                                     int x, int y, int w, int h, int border) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.CopyTexImage2D) {
            _hw->gl.ActiveTexture(kGlTexture0 + _active_tex_unit);
            _hw->gl.CopyTexImage2D(target, level, internalformat, x, y, w, h, border);
        }
    }
#else
    (void)target; (void)level; (void)internalformat; (void)x; (void)y; (void)w; (void)h; (void)border;
#endif
}

void WebGLContext::copy_tex_sub_image_2d(uint32_t target, int level, int xoff, int yoff,
                                         int x, int y, int w, int h) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.CopyTexSubImage2D) {
            _hw->gl.ActiveTexture(kGlTexture0 + _active_tex_unit);
            _hw->gl.CopyTexSubImage2D(target, level, xoff, yoff, x, y, w, h);
        }
    }
#else
    (void)target; (void)level; (void)xoff; (void)yoff; (void)x; (void)y; (void)w; (void)h;
#endif
}

void WebGLContext::tex_parameter_i(uint32_t target, uint32_t pname, int param) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.TexParameteri) {
            _hw->gl.ActiveTexture(kGlTexture0 + _active_tex_unit);
            _hw->gl.TexParameteri(target, pname, param);
        }
    }
#else
    (void)target; (void)pname; (void)param;
#endif
}

void WebGLContext::tex_parameter_f(uint32_t target, uint32_t pname, float param) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.TexParameterf) {
            _hw->gl.ActiveTexture(kGlTexture0 + _active_tex_unit);
            _hw->gl.TexParameterf(target, pname, param);
        }
    }
#else
    (void)target; (void)pname; (void)param;
#endif
}

void WebGLContext::generate_mipmap(uint32_t target) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.GenerateMipmap) {
            _hw->gl.ActiveTexture(kGlTexture0 + _active_tex_unit);
            _hw->gl.GenerateMipmap(target);
        }
    }
#else
    (void)target;
#endif
}

uint32_t WebGLContext::create_sampler() {
    uint32_t id = _next_id++;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.GenSamplers) {
            GLuint gl_id = 0;
            _hw->gl.GenSamplers(1, &gl_id);
            _hw->samplers[id] = gl_id;
        }
    }
#endif
    return id;
}

void WebGLContext::delete_sampler(uint32_t id) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        auto it = _hw->samplers.find(id);
        if (it != _hw->samplers.end()) {
            GLuint gl_id = it->second;
            _hw->samplers.erase(it);
            HwScope scope(this, _hw.get());
            if (scope.active && _hw->gl.DeleteSamplers && gl_id) _hw->gl.DeleteSamplers(1, &gl_id);
        }
    }
#else
    (void)id;
#endif
}

void WebGLContext::bind_sampler(uint32_t unit, uint32_t sampler) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        GLuint gl_id = _hw->lookup(_hw->samplers, sampler);
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.BindSampler) _hw->gl.BindSampler(unit, gl_id);
    }
#else
    (void)unit; (void)sampler;
#endif
}

void WebGLContext::sampler_parameter_i(uint32_t sampler, uint32_t pname, int param) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        GLuint gl_id = _hw->lookup(_hw->samplers, sampler);
        if (!gl_id) return;
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.SamplerParameteri) _hw->gl.SamplerParameteri(gl_id, pname, param);
    }
#else
    (void)sampler; (void)pname; (void)param;
#endif
}

void WebGLContext::sampler_parameter_f(uint32_t sampler, uint32_t pname, float param) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        GLuint gl_id = _hw->lookup(_hw->samplers, sampler);
        if (!gl_id) return;
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.SamplerParameterf) _hw->gl.SamplerParameterf(gl_id, pname, param);
    }
#else
    (void)sampler; (void)pname; (void)param;
#endif
}

// ============================================================================
// Framebuffers & Renderbuffers
// ============================================================================

uint32_t WebGLContext::create_framebuffer() {
    uint32_t id = _next_id++;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.GenFramebuffers) {
            GLuint gl_id = 0;
            _hw->gl.GenFramebuffers(1, &gl_id);
            _hw->fbos[id] = gl_id;
        }
    }
#endif
    return id;
}

void WebGLContext::delete_framebuffer(uint32_t id) {
    if (_bound_draw_fbo == id) _bound_draw_fbo = 0;
    if (_bound_read_fbo == id) _bound_read_fbo = 0;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        auto it = _hw->fbos.find(id);
        if (it != _hw->fbos.end()) {
            GLuint gl_id = it->second;
            _hw->fbos.erase(it);
            HwScope scope(this, _hw.get());
            if (scope.active && _hw->gl.DeleteFramebuffers && gl_id) _hw->gl.DeleteFramebuffers(1, &gl_id);
            if (_hw->cur_draw_fbo == gl_id) {
                _hw->cur_draw_fbo = _hw->default_fbo;
                if (scope.active) _hw->gl.BindFramebuffer(kGlDrawFramebuffer, _hw->default_fbo);
            }
            if (_hw->cur_read_fbo == gl_id) {
                _hw->cur_read_fbo = _hw->default_fbo;
                if (scope.active) _hw->gl.BindFramebuffer(kGlReadFramebuffer, _hw->default_fbo);
            }
        }
    }
#endif
}

void WebGLContext::bind_framebuffer(uint32_t target, uint32_t id) {
    if (target == kGlFramebuffer) {
        _bound_draw_fbo = id;
        _bound_read_fbo = id;
    } else if (target == kGlDrawFramebuffer) {
        _bound_draw_fbo = id;
    } else if (target == kGlReadFramebuffer) {
        _bound_read_fbo = id;
    }
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        GLuint gl_id = _hw->resolve_fbo(id);
        if (target == kGlFramebuffer) {
            _hw->cur_draw_fbo = gl_id;
            _hw->cur_read_fbo = gl_id;
        } else if (target == kGlDrawFramebuffer) {
            _hw->cur_draw_fbo = gl_id;
        } else if (target == kGlReadFramebuffer) {
            _hw->cur_read_fbo = gl_id;
        }
        HwScope scope(this, _hw.get());
        if (scope.active) _hw->gl.BindFramebuffer(target, gl_id);
    }
#endif
}

void WebGLContext::framebuffer_texture_2d(uint32_t target, uint32_t attachment, uint32_t textarget,
                                          uint32_t texture, int level) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        GLuint gl_tex = _hw->lookup(_hw->textures, texture);
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.FramebufferTexture2D) {
            _hw->gl.FramebufferTexture2D(target, attachment, textarget, gl_tex, level);
        }
    }
#else
    (void)target; (void)attachment; (void)textarget; (void)texture; (void)level;
#endif
}

void WebGLContext::framebuffer_texture_layer(uint32_t target, uint32_t attachment,
                                             uint32_t texture, int level, int layer) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        GLuint gl_tex = _hw->lookup(_hw->textures, texture);
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.FramebufferTextureLayer) {
            _hw->gl.FramebufferTextureLayer(target, attachment, gl_tex, level, layer);
        }
    }
#else
    (void)target; (void)attachment; (void)texture; (void)level; (void)layer;
#endif
}

void WebGLContext::framebuffer_renderbuffer(uint32_t target, uint32_t attachment,
                                            uint32_t rbtarget, uint32_t renderbuffer) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        GLuint gl_rb = _hw->lookup(_hw->rbos, renderbuffer);
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.FramebufferRenderbuffer) {
            if (attachment == kGlDepthStencilAttach && !_hw->has_es3) {
                _hw->gl.FramebufferRenderbuffer(target, kGlDepthAttachment, rbtarget, gl_rb);
                _hw->gl.FramebufferRenderbuffer(target, kGlStencilAttachment, rbtarget, gl_rb);
            } else {
                _hw->gl.FramebufferRenderbuffer(target, attachment, rbtarget, gl_rb);
            }
        }
    }
#else
    (void)target; (void)attachment; (void)rbtarget; (void)renderbuffer;
#endif
}

uint32_t WebGLContext::check_framebuffer_status(uint32_t target) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.CheckFramebufferStatus) {
            return _hw->gl.CheckFramebufferStatus(target);
        }
    }
#else
    (void)target;
#endif
    return kGlFramebufferComplete;
}

void WebGLContext::blit_framebuffer(int sx0, int sy0, int sx1, int sy1,
                                    int dx0, int dy0, int dx1, int dy1,
                                    uint32_t mask, uint32_t filter) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.BlitFramebuffer) {
            _hw->gl.BlitFramebuffer(sx0, sy0, sx1, sy1, dx0, dy0, dx1, dy1, mask, filter);
            if (_bound_draw_fbo == 0) _dirty_readback = true;
        }
    }
#else
    (void)sx0; (void)sy0; (void)sx1; (void)sy1;
    (void)dx0; (void)dy0; (void)dx1; (void)dy1;
    (void)mask; (void)filter;
#endif
}

void WebGLContext::draw_buffers(const uint32_t* bufs, size_t count) {
    if (!bufs || count == 0) return;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (!scope.active || !_hw->gl.DrawBuffers) return;
        std::vector<GLenum> mapped(count);
        for (size_t i = 0; i < count; ++i) {
            mapped[i] = (_bound_draw_fbo == 0 && bufs[i] == kGlBack) ? kGlColorAttachment0 : bufs[i];
        }
        _hw->gl.DrawBuffers(static_cast<GLsizei>(mapped.size()), mapped.data());
    }
#endif
}

void WebGLContext::read_buffer(uint32_t mode) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        GLenum mapped = (_bound_read_fbo == 0 && mode == kGlBack) ? kGlColorAttachment0 : mode;
        _hw->cur_read_buf = mapped;
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.ReadBuffer) _hw->gl.ReadBuffer(mapped);
    }
#else
    (void)mode;
#endif
}

void WebGLContext::invalidate_framebuffer(uint32_t target, const uint32_t* attachments, size_t count) {
    if (!attachments || count == 0) return;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (!scope.active || !_hw->gl.InvalidateFramebuffer) return;
        bool is_def = (target == kGlReadFramebuffer) ? (_bound_read_fbo == 0) : (_bound_draw_fbo == 0);
        std::vector<GLenum> mapped(count);
        for (size_t i = 0; i < count; ++i) {
            GLenum a = attachments[i];
            if (is_def) {
                if (a == kGlColor) a = kGlColorAttachment0;
                else if (a == kGlDepth) a = kGlDepthAttachment;
                else if (a == kGlStencil) a = kGlStencilAttachment;
            }
            mapped[i] = a;
        }
        _hw->gl.InvalidateFramebuffer(target, static_cast<GLsizei>(mapped.size()), mapped.data());
    }
#else
    (void)target;
#endif
}

uint32_t WebGLContext::create_renderbuffer() {
    uint32_t id = _next_id++;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.GenRenderbuffers) {
            GLuint gl_id = 0;
            _hw->gl.GenRenderbuffers(1, &gl_id);
            _hw->rbos[id] = gl_id;
        }
    }
#endif
    return id;
}

void WebGLContext::delete_renderbuffer(uint32_t id) {
    if (_bound_rbo == id) _bound_rbo = 0;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        auto it = _hw->rbos.find(id);
        if (it != _hw->rbos.end()) {
            GLuint gl_id = it->second;
            _hw->rbos.erase(it);
            HwScope scope(this, _hw.get());
            if (scope.active && _hw->gl.DeleteRenderbuffers && gl_id) _hw->gl.DeleteRenderbuffers(1, &gl_id);
        }
    }
#endif
}

void WebGLContext::bind_renderbuffer(uint32_t target, uint32_t id) {
    _bound_rbo = id;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        GLuint gl_id = _hw->lookup(_hw->rbos, id);
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.BindRenderbuffer) _hw->gl.BindRenderbuffer(target, gl_id);
    }
#else
    (void)target;
#endif
}

void WebGLContext::renderbuffer_storage(uint32_t target, uint32_t internalformat, int w, int h) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.RenderbufferStorage) {
            _hw->gl.RenderbufferStorage(target, normalize_rbo_format(internalformat), w, h);
        }
    }
#else
    (void)target; (void)internalformat; (void)w; (void)h;
#endif
}

void WebGLContext::renderbuffer_storage_multisample(uint32_t target, int samples, uint32_t internalformat,
                                                    int w, int h) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.RenderbufferStorageMultisample) {
            _hw->gl.RenderbufferStorageMultisample(target, samples, normalize_rbo_format(internalformat), w, h);
        }
    }
#else
    (void)target; (void)samples; (void)internalformat; (void)w; (void)h;
#endif
}

// ============================================================================
// Drawing & Readback
// ============================================================================

void WebGLContext::draw_arrays(uint32_t mode, int first, int count) {
    if (first < 0 || count < 0) {
        if (_sw_error == kGlNoError) _sw_error = kGlInvalidValue;
        return;
    }
    if (count == 0) return;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        const uint64_t max_vtx = static_cast<uint64_t>(first) + static_cast<uint64_t>(count) - 1ULL;
        if (!_hw->validate_draw_attribs(_bound_vao, max_vtx, 1ULL)) {
            if (_sw_error == kGlNoError) _sw_error = kGlInvalidOperation;
            return;
        }
        HwScope scope(this, _hw.get());
        if (scope.active) {
            _hw->gl.Viewport(_vp_x, _vp_y, _vp_w, _vp_h);
            _hw->gl.Scissor(_sc_x, _sc_y, _sc_w, _sc_h);
            _hw->gl.DrawArrays(mode, first, count);
            if (_bound_draw_fbo == 0) _dirty_readback = true;
        }
        return;
    }
#endif
    auto pit = _programs.find(_bound_program);
    if (pit == _programs.end() || !pit->second.linked) return;
    std::vector<Vertex> verts;
    verts.reserve(static_cast<size_t>(count));
    for (int i = 0; i < count; ++i) {
        verts.push_back(fetch_vertex(pit->second, static_cast<uint32_t>(first) + static_cast<uint32_t>(i)));
    }
    if (_img) {
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(_img->pixels_mu);
#endif
        draw_vertex_list(mode, verts);
        _img->anim_version.fetch_add(1u, std::memory_order_release);
        _img->content_version.fetch_add(1u, std::memory_order_release);
    }
}

void WebGLContext::draw_elements(uint32_t mode, int count, uint32_t type, int offset) {
    if (count < 0 || offset < 0) {
        if (_sw_error == kGlNoError) _sw_error = kGlInvalidValue;
        return;
    }
    if (count == 0) return;
    uint64_t elem_sz = 0;
    if (type == kGlUnsignedByte) elem_sz = 1u;
    else if (type == kGlUnsignedShort) elem_sz = 2u;
    else if (type == kGlUnsignedInt) elem_sz = 4u;
    else {
        if (_sw_error == kGlNoError) _sw_error = kGlInvalidEnum;
        return;
    }
    if (_bound_elem_buf == 0 || (static_cast<uint64_t>(offset) % elem_sz) != 0) {
        if (_sw_error == kGlNoError) _sw_error = kGlInvalidOperation;
        return;
    }
    const uint64_t off64 = static_cast<uint64_t>(offset);
    const uint64_t req_bytes = static_cast<uint64_t>(count) * elem_sz;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        auto sit = _hw->buffer_sizes.find(_bound_elem_buf);
        const uint64_t ebo_sz = (sit != _hw->buffer_sizes.end()) ? static_cast<uint64_t>(sit->second) : 0ULL;
        if (_hw->cur_elem_buf == 0 || req_bytes > ebo_sz || off64 > ebo_sz - req_bytes ||
            !_hw->validate_draw_attribs(_bound_vao, 0ULL, 1ULL)) {
            if (_sw_error == kGlNoError) _sw_error = kGlInvalidOperation;
            return;
        }
        HwScope scope(this, _hw.get());
        if (scope.active) {
            _hw->gl.Viewport(_vp_x, _vp_y, _vp_w, _vp_h);
            _hw->gl.Scissor(_sc_x, _sc_y, _sc_w, _sc_h);
            _hw->gl.DrawElements(mode, count, type,
                                 reinterpret_cast<const void*>(static_cast<uintptr_t>(off64)));
            if (_bound_draw_fbo == 0) _dirty_readback = true;
        }
        return;
    }
#endif
    auto bit = _buffers.find(_bound_elem_buf);
    const uint64_t ebo_sz = (bit != _buffers.end()) ? static_cast<uint64_t>(bit->second.data.size()) : 0ULL;
    if (bit == _buffers.end() || req_bytes > ebo_sz || off64 > ebo_sz - req_bytes) {
        if (_sw_error == kGlNoError) _sw_error = kGlInvalidOperation;
        return;
    }
    auto pit = _programs.find(_bound_program);
    if (pit == _programs.end() || !pit->second.linked) return;
    const auto& eb = bit->second.data;
    std::vector<Vertex> verts;
    verts.reserve(static_cast<size_t>(count));
    for (int i = 0; i < count; ++i) {
        const size_t off = static_cast<size_t>(off64 + static_cast<uint64_t>(i) * elem_sz);
        uint32_t idx = 0;
        if (elem_sz == 1) idx = eb[off];
        else if (elem_sz == 2) { uint16_t u16 = 0; std::memcpy(&u16, eb.data() + off, 2); idx = u16; }
        else std::memcpy(&idx, eb.data() + off, 4);
        verts.push_back(fetch_vertex(pit->second, idx));
    }
    if (_img) {
#ifndef BRWSR_KRNL
        std::lock_guard<std::mutex> lk(_img->pixels_mu);
#endif
        draw_vertex_list(mode, verts);
        _img->anim_version.fetch_add(1u, std::memory_order_release);
        _img->content_version.fetch_add(1u, std::memory_order_release);
    }
}

void WebGLContext::draw_arrays_instanced(uint32_t mode, int first, int count, int instance_count) {
    if (first < 0 || count < 0 || instance_count < 0) {
        if (_sw_error == kGlNoError) _sw_error = kGlInvalidValue;
        return;
    }
    if (count == 0 || instance_count == 0) return;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        const uint64_t max_vtx = static_cast<uint64_t>(first) + static_cast<uint64_t>(count) - 1ULL;
        if (!_hw->validate_draw_attribs(_bound_vao, max_vtx, static_cast<uint64_t>(instance_count))) {
            if (_sw_error == kGlNoError) _sw_error = kGlInvalidOperation;
            return;
        }
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.DrawArraysInstanced) {
            _hw->gl.Viewport(_vp_x, _vp_y, _vp_w, _vp_h);
            _hw->gl.Scissor(_sc_x, _sc_y, _sc_w, _sc_h);
            _hw->gl.DrawArraysInstanced(mode, first, count, instance_count);
            if (_bound_draw_fbo == 0) _dirty_readback = true;
        }
        return;
    }
#endif
    draw_arrays(mode, first, count);
}

void WebGLContext::draw_elements_instanced(uint32_t mode, int count, uint32_t type, int offset, int instance_count) {
    if (count < 0 || offset < 0 || instance_count < 0) {
        if (_sw_error == kGlNoError) _sw_error = kGlInvalidValue;
        return;
    }
    if (count == 0 || instance_count == 0) return;
    uint64_t elem_sz = 0;
    if (type == kGlUnsignedByte) elem_sz = 1u;
    else if (type == kGlUnsignedShort) elem_sz = 2u;
    else if (type == kGlUnsignedInt) elem_sz = 4u;
    else {
        if (_sw_error == kGlNoError) _sw_error = kGlInvalidEnum;
        return;
    }
    if (_bound_elem_buf == 0 || (static_cast<uint64_t>(offset) % elem_sz) != 0) {
        if (_sw_error == kGlNoError) _sw_error = kGlInvalidOperation;
        return;
    }
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        const uint64_t off64 = static_cast<uint64_t>(offset);
        const uint64_t req_bytes = static_cast<uint64_t>(count) * elem_sz;
        auto sit = _hw->buffer_sizes.find(_bound_elem_buf);
        const uint64_t ebo_sz = (sit != _hw->buffer_sizes.end()) ? static_cast<uint64_t>(sit->second) : 0ULL;
        if (_hw->cur_elem_buf == 0 || req_bytes > ebo_sz || off64 > ebo_sz - req_bytes ||
            !_hw->validate_draw_attribs(_bound_vao, 0ULL, static_cast<uint64_t>(instance_count))) {
            if (_sw_error == kGlNoError) _sw_error = kGlInvalidOperation;
            return;
        }
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.DrawElementsInstanced) {
            _hw->gl.Viewport(_vp_x, _vp_y, _vp_w, _vp_h);
            _hw->gl.Scissor(_sc_x, _sc_y, _sc_w, _sc_h);
            _hw->gl.DrawElementsInstanced(mode, count, type,
                                          reinterpret_cast<const void*>(static_cast<uintptr_t>(off64)),
                                          instance_count);
            if (_bound_draw_fbo == 0) _dirty_readback = true;
        }
        return;
    }
#endif
    draw_elements(mode, count, type, offset);
}

void WebGLContext::draw_range_elements(uint32_t mode, uint32_t start, uint32_t end,
                                       int count, uint32_t type, int offset) {
    if (count < 0 || offset < 0 || end < start) {
        if (_sw_error == kGlNoError) _sw_error = kGlInvalidValue;
        return;
    }
    if (count == 0) return;
    uint64_t elem_sz = 0;
    if (type == kGlUnsignedByte) elem_sz = 1u;
    else if (type == kGlUnsignedShort) elem_sz = 2u;
    else if (type == kGlUnsignedInt) elem_sz = 4u;
    else {
        if (_sw_error == kGlNoError) _sw_error = kGlInvalidEnum;
        return;
    }
    if (_bound_elem_buf == 0 || (static_cast<uint64_t>(offset) % elem_sz) != 0) {
        if (_sw_error == kGlNoError) _sw_error = kGlInvalidOperation;
        return;
    }
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        const uint64_t off64 = static_cast<uint64_t>(offset);
        const uint64_t req_bytes = static_cast<uint64_t>(count) * elem_sz;
        auto sit = _hw->buffer_sizes.find(_bound_elem_buf);
        const uint64_t ebo_sz = (sit != _hw->buffer_sizes.end()) ? static_cast<uint64_t>(sit->second) : 0ULL;
        if (_hw->cur_elem_buf == 0 || req_bytes > ebo_sz || off64 > ebo_sz - req_bytes ||
            !_hw->validate_draw_attribs(_bound_vao, 0ULL, 1ULL)) {
            if (_sw_error == kGlNoError) _sw_error = kGlInvalidOperation;
            return;
        }
        HwScope scope(this, _hw.get());
        if (scope.active) {
            _hw->gl.Viewport(_vp_x, _vp_y, _vp_w, _vp_h);
            _hw->gl.Scissor(_sc_x, _sc_y, _sc_w, _sc_h);
            const void* ptr = reinterpret_cast<const void*>(static_cast<uintptr_t>(off64));
            if (_hw->gl.DrawRangeElements) _hw->gl.DrawRangeElements(mode, start, end, count, type, ptr);
            else _hw->gl.DrawElements(mode, count, type, ptr);
            if (_bound_draw_fbo == 0) _dirty_readback = true;
        }
        return;
    }
#endif
    (void)start; (void)end;
    draw_elements(mode, count, type, offset);
}

void WebGLContext::read_pixels(int x, int y, int w, int h, std::vector<uint8_t>& out_rgba) const {
    if (w <= 0 || h <= 0 || w > 16384 || h > 16384) {
        out_rgba.clear();
        return;
    }
    const uint64_t total_bytes64 = static_cast<uint64_t>(w) * static_cast<uint64_t>(h) * 4ULL;
    if (total_bytes64 > kMaxWebGlTexBytes ||
        total_bytes64 > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
        out_rgba.clear();
        return;
    }
    out_rgba.assign(static_cast<size_t>(total_bytes64), 0);
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (!scope.active) return;
        auto& g = _hw->gl;
        if (_bound_pixel_pack_buf != 0) g.BindBuffer(kGlPixelPackBuffer, 0);
        g.PixelStorei(kGlPackAlignment, 1);
        if (_hw->has_es3) {
            g.PixelStorei(kGlPackRowLength, 0);
            g.PixelStorei(kGlPackSkipRows, 0);
            g.PixelStorei(kGlPackSkipPixels, 0);
        }
        g.ReadPixels(x, y, w, h, kGlRgba, kGlUnsignedByte, out_rgba.data());
        g.PixelStorei(kGlPackAlignment, _pack_alignment);
        if (_hw->has_es3) {
            g.PixelStorei(kGlPackRowLength, _pack_row_length);
            g.PixelStorei(kGlPackSkipRows, _pack_skip_rows);
            g.PixelStorei(kGlPackSkipPixels, _pack_skip_pixels);
        }
        if (_bound_pixel_pack_buf != 0) {
            g.BindBuffer(kGlPixelPackBuffer, _hw->lookup(_hw->buffers, _bound_pixel_pack_buf));
        }
        return;
    }
#endif
    if (!_img) return;
#ifndef BRWSR_KRNL
    std::lock_guard<std::mutex> lk(_img->pixels_mu);
#endif
    if (!_img->valid_unlocked()) return;
    for (int row = 0; row < h; ++row) {
        int src_y = _h - 1 - (y + row);
        if (src_y < 0 || src_y >= _h) continue;
        for (int col = 0; col < w; ++col) {
            int src_x = x + col;
            if (src_x < 0 || src_x >= _w) continue;
            const uint8_t* sp = _img->rgba.data() + (static_cast<size_t>(src_y) * _w + src_x) * 4u;
            uint8_t* dp = out_rgba.data() + (static_cast<size_t>(row) * w + col) * 4u;
            std::memcpy(dp, sp, 4);
        }
    }
}

void WebGLContext::read_pixels_full(int x, int y, int w, int h, uint32_t format, uint32_t type,
                                    uint8_t* out, size_t out_len) const {
    if (w <= 0 || h <= 0 || w > 16384 || h > 16384) return;
    uint64_t need = 0;
    if (!compute_pixel_transfer_bytes_2d(w, h, format, type, _pack_alignment,
                                         _pack_row_length, _pack_skip_rows, _pack_skip_pixels, need)) {
        return;
    }
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (!scope.active) return;
        if (_bound_pixel_pack_buf != 0) {
            auto pbit = _hw->buffer_sizes.find(_bound_pixel_pack_buf);
            if (pbit == _hw->buffer_sizes.end()) return;
            const uint64_t pbo_off = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(out));
            const uint64_t pbo_sz = static_cast<uint64_t>(pbit->second);
            if (need > pbo_sz || pbo_off > pbo_sz - need) return;
            _hw->gl.ReadPixels(x, y, w, h, format, type, out);
            return;
        }
        if (!out || out_len == 0 || static_cast<uint64_t>(out_len) < need) return;
        _hw->gl.ReadPixels(x, y, w, h, format, type, out);
        return;
    }
#endif
    (void)format; (void)type;
    if (!out || out_len == 0) return;
    std::vector<uint8_t> px;
    read_pixels(x, y, w, h, px);
    size_t n = std::min(out_len, px.size());
    std::memcpy(out, px.data(), n);
}

// ============================================================================
// Queries & Fence Sync Objects
// ============================================================================

uint32_t WebGLContext::create_query() {
    uint32_t id = _next_id++;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.GenQueries) {
            GLuint gl_id = 0;
            _hw->gl.GenQueries(1, &gl_id);
            _hw->queries[id] = gl_id;
        }
    }
#endif
    return id;
}

void WebGLContext::delete_query(uint32_t id) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        auto it = _hw->queries.find(id);
        if (it != _hw->queries.end()) {
            GLuint gl_id = it->second;
            _hw->queries.erase(it);
            HwScope scope(this, _hw.get());
            if (scope.active && _hw->gl.DeleteQueries && gl_id) _hw->gl.DeleteQueries(1, &gl_id);
        }
    }
#else
    (void)id;
#endif
}

void WebGLContext::begin_query(uint32_t target, uint32_t id) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        GLuint gl_id = _hw->lookup(_hw->queries, id);
        if (!gl_id) return;
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.BeginQuery) _hw->gl.BeginQuery(target, gl_id);
    }
#else
    (void)target; (void)id;
#endif
}

void WebGLContext::end_query(uint32_t target) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.EndQuery) _hw->gl.EndQuery(target);
    }
#else
    (void)target;
#endif
}

uint32_t WebGLContext::get_query_param(uint32_t id, uint32_t pname) const {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        GLuint gl_id = _hw->lookup(_hw->queries, id);
        if (!gl_id) return 0;
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.GetQueryObjectuiv) {
            GLuint v = 0;
            _hw->gl.GetQueryObjectuiv(gl_id, pname, &v);
            return v;
        }
    }
#else
    (void)id; (void)pname;
#endif
    return 1;
}

uint32_t WebGLContext::fence_sync(uint32_t condition, uint32_t flags) {
    uint32_t id = _next_id++;
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.FenceSync) {
            _hw->syncs[id] = _hw->gl.FenceSync(condition, flags);
        }
    }
#else
    (void)condition; (void)flags;
#endif
    return id;
}

void WebGLContext::delete_sync(uint32_t id) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        auto it = _hw->syncs.find(id);
        if (it != _hw->syncs.end()) {
            GlSyncT s = it->second;
            _hw->syncs.erase(it);
            HwScope scope(this, _hw.get());
            if (scope.active && _hw->gl.DeleteSync && s) _hw->gl.DeleteSync(s);
        }
    }
#else
    (void)id;
#endif
}

uint32_t WebGLContext::client_wait_sync(uint32_t id, uint32_t flags, uint64_t timeout_ns) {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        auto it = _hw->syncs.find(id);
        if (it == _hw->syncs.end() || !it->second) return kGlAlreadySignaled;
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.ClientWaitSync) {
            return _hw->gl.ClientWaitSync(it->second, flags, timeout_ns);
        }
    }
#else
    (void)id; (void)flags; (void)timeout_ns;
#endif
    return kGlAlreadySignaled;
}

int WebGLContext::get_sync_param(uint32_t id, uint32_t pname) const {
#if defined(BRWSR_HAS_GL) || defined(BRWSR_KRNL)
    if (_is_hw && _hw) {
        auto it = _hw->syncs.find(id);
        if (it == _hw->syncs.end() || !it->second) return 0;
        HwScope scope(this, _hw.get());
        if (scope.active && _hw->gl.GetSynciv) {
            GLint val = 0;
            GLsizei len = 0;
            _hw->gl.GetSynciv(it->second, pname, 1, &len, &val);
            return static_cast<int>(val);
        }
    }
#else
    (void)id;
#endif
    return (pname == kGlSyncStatus) ? static_cast<int>(kGlSignaled) : 0;
}

// ============================================================================
// Software Fallback Rasterizer (zero-dep builds or unavailable EGL/GL)
// ============================================================================

void WebGLContext::read_attrib_vec4(int loc, uint32_t index, float out[4]) const {
    out[0] = 0; out[1] = 0; out[2] = 0; out[3] = 1;
    if (loc < 0 || loc >= 16) return;
    const auto& a = _attribs[static_cast<size_t>(loc)];
    if (!a.enabled || a.size <= 0 || a.size > 4 || a.offset < 0 || a.stride < 0) return;
    auto bit = _buffers.find(a.buffer_id);
    if (bit == _buffers.end()) return;
    const auto& buf = bit->second.data;

    uint64_t comp_sz = 4ULL;
    if (a.type == kGlUnsignedByte || a.type == kGlByte) comp_sz = 1ULL;
    else if (a.type == kGlUnsignedShort || a.type == kGlShort ||
             a.type == kGlHalfFloat || a.type == kGlHalfFloatOes) comp_sz = 2ULL;

    const uint64_t stride = a.stride > 0
        ? static_cast<uint64_t>(a.stride)
        : (static_cast<uint64_t>(a.size) * comp_sz);
    const uint64_t idx_bytes = static_cast<uint64_t>(index) * stride;
    const uint64_t offset64 = static_cast<uint64_t>(a.offset);
    if (idx_bytes > std::numeric_limits<uint64_t>::max() - offset64) return;
    const uint64_t base = offset64 + idx_bytes;
    const uint64_t buf_sz = static_cast<uint64_t>(buf.size());

    for (int c = 0; c < a.size; ++c) {
        const uint64_t comp_off = static_cast<uint64_t>(c) * comp_sz;
        if (comp_off > std::numeric_limits<uint64_t>::max() - base) break;
        const uint64_t off64 = base + comp_off;
        if (comp_sz > buf_sz || off64 > buf_sz - comp_sz) break;
        const size_t off = static_cast<size_t>(off64);
        if (a.type == kGlFloat) {
            float fv = 0;
            std::memcpy(&fv, buf.data() + off, 4);
            out[c] = fv;
        } else if (a.type == kGlUnsignedByte) {
            uint8_t b = buf[off];
            out[c] = a.normalized ? (b / 255.0f) : static_cast<float>(b);
        } else if (a.type == kGlUnsignedShort) {
            uint16_t s = 0;
            std::memcpy(&s, buf.data() + off, 2);
            out[c] = a.normalized ? (s / 65535.0f) : static_cast<float>(s);
        }
    }
}

WebGLContext::Vertex WebGLContext::fetch_vertex(const Program& prog, uint32_t index) const {
    Vertex v;
    float pos[4] = {0, 0, 0, 1};
    read_attrib_vec4(prog.pos_attr, index, pos);

    if (prog.mat_uni >= 0 && prog.uniforms[static_cast<size_t>(prog.mat_uni)].is_set) {
        const float* m = prog.uniforms[static_cast<size_t>(prog.mat_uni)].mat4;
        float tx = m[0]*pos[0] + m[4]*pos[1] + m[8]*pos[2]  + m[12]*pos[3];
        float ty = m[1]*pos[0] + m[5]*pos[1] + m[9]*pos[2]  + m[13]*pos[3];
        float tz = m[2]*pos[0] + m[6]*pos[1] + m[10]*pos[2] + m[14]*pos[3];
        float tw = m[3]*pos[0] + m[7]*pos[1] + m[11]*pos[2] + m[15]*pos[3];
        pos[0] = tx; pos[1] = ty; pos[2] = tz; pos[3] = tw;
    }

    float inv_w = (std::fabs(pos[3]) > 1e-6f) ? (1.0f / pos[3]) : 1.0f;
    float ndc_x = pos[0] * inv_w;
    float ndc_y = pos[1] * inv_w;
    float ndc_z = pos[2] * inv_w;

    v.x = static_cast<float>(_vp_x) + (ndc_x * 0.5f + 0.5f) * static_cast<float>(_vp_w);
    v.y = static_cast<float>(_h) - (static_cast<float>(_vp_y) + (ndc_y * 0.5f + 0.5f) * static_cast<float>(_vp_h));
    v.z = ndc_z * 0.5f + 0.5f;
    v.w = inv_w;

    if (prog.color_attr >= 0 && _attribs[static_cast<size_t>(prog.color_attr)].enabled) {
        float col[4] = {1, 1, 1, 1};
        read_attrib_vec4(prog.color_attr, index, col);
        v.r = col[0]; v.g = col[1]; v.b = col[2]; v.a = col[3];
    } else if (prog.color_uni >= 0 && prog.uniforms[static_cast<size_t>(prog.color_uni)].is_set) {
        const auto& u = prog.uniforms[static_cast<size_t>(prog.color_uni)];
        v.r = u.vec[0]; v.g = u.vec[1]; v.b = u.vec[2]; v.a = u.vec[3];
    } else if (prog.has_const_color) {
        v.r = prog.const_color[0]; v.g = prog.const_color[1];
        v.b = prog.const_color[2]; v.a = prog.const_color[3];
    }

    if (prog.uv_attr >= 0 && _attribs[static_cast<size_t>(prog.uv_attr)].enabled) {
        float uv[4] = {0, 0, 0, 1};
        read_attrib_vec4(prog.uv_attr, index, uv);
        v.u = uv[0]; v.v = uv[1];
    }
    return v;
}

void WebGLContext::plot_fragment(int px, int py, float z, float r, float g, float b, float a) {
    if (px < 0 || py < 0 || px >= _w || py >= _h) return;
    if (_scissor_test) {
        int top = _h - (_sc_y + _sc_h);
        int bot = _h - _sc_y;
        if (px < _sc_x || px >= _sc_x + _sc_w || py < top || py >= bot) return;
    }
    const size_t idx = static_cast<size_t>(py) * static_cast<size_t>(_w) + static_cast<size_t>(px);
    if (_depth_test) {
        bool pass = (_depth_func == 0x0203u) ? (z <= _depth[idx]) : (z < _depth[idx]);
        if (!pass) return;
        if (_depth_mask) _depth[idx] = z;
    }

    uint8_t* dst = _img->rgba.data() + idx * 4u;
    if (_blend && _blend_src == 0x0302u && _blend_dst == 0x0303u) {
        float sa = std::clamp(a, 0.0f, 1.0f);
        float da = 1.0f - sa;
        if (_color_mask[0]) dst[0] = f_to_u8(r * sa + (dst[0] / 255.0f) * da);
        if (_color_mask[1]) dst[1] = f_to_u8(g * sa + (dst[1] / 255.0f) * da);
        if (_color_mask[2]) dst[2] = f_to_u8(b * sa + (dst[2] / 255.0f) * da);
        if (_color_mask[3]) dst[3] = f_to_u8(sa + (dst[3] / 255.0f) * da);
    } else {
        if (_color_mask[0]) dst[0] = f_to_u8(r);
        if (_color_mask[1]) dst[1] = f_to_u8(g);
        if (_color_mask[2]) dst[2] = f_to_u8(b);
        if (_color_mask[3]) dst[3] = f_to_u8(a);
    }
}

void WebGLContext::raster_triangle(const Vertex& v0, const Vertex& v1, const Vertex& v2, const Texture* tex) {
    float min_xf = std::min({v0.x, v1.x, v2.x});
    float max_xf = std::max({v0.x, v1.x, v2.x});
    float min_yf = std::min({v0.y, v1.y, v2.y});
    float max_yf = std::max({v0.y, v1.y, v2.y});
    if (!std::isfinite(min_xf) || !std::isfinite(max_xf) ||
        !std::isfinite(min_yf) || !std::isfinite(max_yf)) return;

    int x0 = std::max(0, static_cast<int>(std::floor(min_xf)));
    int x1 = std::min(_w - 1, static_cast<int>(std::ceil(max_xf)));
    int y0 = std::max(0, static_cast<int>(std::floor(min_yf)));
    int y1 = std::min(_h - 1, static_cast<int>(std::ceil(max_yf)));

    auto edge = [](float ax, float ay, float bx, float by, float px, float py) {
        return (px - ax) * (by - ay) - (py - ay) * (bx - ax);
    };
    float area = edge(v0.x, v0.y, v1.x, v1.y, v2.x, v2.y);
    if (!std::isfinite(area) || std::fabs(area) < 1e-5f) return;
    float inv_area = 1.0f / area;

    for (int py = y0; py <= y1; ++py) {
        float cy = static_cast<float>(py) + 0.5f;
        for (int px = x0; px <= x1; ++px) {
            float cx = static_cast<float>(px) + 0.5f;
            float w0 = edge(v1.x, v1.y, v2.x, v2.y, cx, cy) * inv_area;
            float w1 = edge(v2.x, v2.y, v0.x, v0.y, cx, cy) * inv_area;
            float w2 = 1.0f - w0 - w1;
            if (w0 < -1e-4f || w1 < -1e-4f || w2 < -1e-4f) continue;

            float z = w0 * v0.z + w1 * v1.z + w2 * v2.z;
            float r = w0 * v0.r + w1 * v1.r + w2 * v2.r;
            float g = w0 * v0.g + w1 * v1.g + w2 * v2.g;
            float b = w0 * v0.b + w1 * v1.b + w2 * v2.b;
            float a = w0 * v0.a + w1 * v1.a + w2 * v2.a;

            if (tex && tex->w > 0 && tex->h > 0 &&
                tex->rgba.size() >= static_cast<size_t>(tex->w) * static_cast<size_t>(tex->h) * 4u) {
                float u_raw = w0 * v0.u + w1 * v1.u + w2 * v2.u;
                float tv_raw = w0 * v0.v + w1 * v1.v + w2 * v2.v;
                float u = std::isfinite(u_raw) ? std::clamp(u_raw, 0.0f, 1.0f) : 0.0f;
                float tv = std::isfinite(tv_raw) ? std::clamp(tv_raw, 0.0f, 1.0f) : 0.0f;
                int tx = std::clamp(static_cast<int>(u * static_cast<float>(tex->w)), 0, tex->w - 1);
                int ty = std::clamp(static_cast<int>(tv * static_cast<float>(tex->h)), 0, tex->h - 1);
                const uint8_t* tp = tex->rgba.data() + (static_cast<size_t>(ty) * static_cast<size_t>(tex->w) + static_cast<size_t>(tx)) * 4u;
                r *= tp[0] / 255.0f;
                g *= tp[1] / 255.0f;
                b *= tp[2] / 255.0f;
                a *= tp[3] / 255.0f;
            }
            plot_fragment(px, py, z, r, g, b, a);
        }
    }
}

void WebGLContext::raster_line(const Vertex& v0, const Vertex& v1, const Texture*) {
    float dx = v1.x - v0.x, dy = v1.y - v0.y;
    int steps = std::max(1, static_cast<int>(std::ceil(std::max(std::fabs(dx), std::fabs(dy)))));
    for (int i = 0; i <= steps; ++i) {
        float t = static_cast<float>(i) / static_cast<float>(steps);
        plot_fragment(static_cast<int>(std::lround(v0.x + dx * t)),
                      static_cast<int>(std::lround(v0.y + dy * t)),
                      v0.z + (v1.z - v0.z) * t,
                      v0.r + (v1.r - v0.r) * t,
                      v0.g + (v1.g - v0.g) * t,
                      v0.b + (v1.b - v0.b) * t,
                      v0.a + (v1.a - v0.a) * t);
    }
}

void WebGLContext::draw_vertex_list(uint32_t mode, const std::vector<Vertex>& verts) {
    const Texture* tex = nullptr;
    auto pit = _programs.find(_bound_program);
    if (pit != _programs.end() && pit->second.tex_uni >= 0) {
        auto tit = _textures.find(_bound_texture);
        if (tit != _textures.end() && tit->second.w > 0) tex = &tit->second;
    }

    if (mode == kGlTriangles) {
        for (size_t i = 0; i + 2 < verts.size(); i += 3)
            raster_triangle(verts[i], verts[i + 1], verts[i + 2], tex);
    } else if (mode == kGlTriangleStrip) {
        for (size_t i = 0; i + 2 < verts.size(); ++i)
            raster_triangle(verts[i], verts[i + 1], verts[i + 2], tex);
    } else if (mode == kGlTriangleFan) {
        for (size_t i = 1; i + 1 < verts.size(); ++i)
            raster_triangle(verts[0], verts[i], verts[i + 1], tex);
    } else if (mode == kGlLines) {
        for (size_t i = 0; i + 1 < verts.size(); i += 2)
            raster_line(verts[i], verts[i + 1], tex);
    } else if (mode == kGlLineStrip) {
        for (size_t i = 0; i + 1 < verts.size(); ++i)
            raster_line(verts[i], verts[i + 1], tex);
    } else if (mode == kGlPoints) {
        for (const auto& v : verts)
            plot_fragment(static_cast<int>(std::lround(v.x)), static_cast<int>(std::lround(v.y)),
                          v.z, v.r, v.g, v.b, v.a);
    }
}

} // namespace brwsr
