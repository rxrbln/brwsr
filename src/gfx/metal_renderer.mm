// Apple Metal GPU compositor for macOS
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/metal_renderer.h"
#include "gfx/sw_raster.h"

#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace brwsr {

namespace {

constexpr int kFramesInFlight = 3;
constexpr size_t kMaxSpareTextures = 8;

// Tiles are opaque; the overlay is premultiplied and blended on top.
const char* const kShaderSource = R"(
#include <metal_stdlib>
using namespace metal;

struct Vert { float2 pos; float2 uv; };
struct VOut { float4 pos [[position]]; float2 uv; };

vertex VOut quad_vertex(uint vid [[vertex_id]], constant Vert* v [[buffer(0)]],
                        constant float2& size [[buffer(1)]]) {
    VOut o;
    float2 p = v[vid].pos / size;
    o.pos = float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);
    o.uv = v[vid].uv;
    return o;
}

fragment float4 tile_fragment(VOut in [[stage_in]], texture2d<float> tex [[texture(0)]],
                              sampler smp [[sampler(0)]]) {
    return float4(tex.sample(smp, in.uv).rgb, 1.0);
}

fragment float4 overlay_fragment(VOut in [[stage_in]], texture2d<float> tex [[texture(0)]],
                                 sampler smp [[sampler(0)]]) {
    return tex.sample(smp, in.uv);
}
)";

struct QuadVert {
    float x, y, u, v;
};

struct RowSpan {
    int y0 = 0, y1 = 0;
    bool empty() const { return y1 <= y0; }
    RowSpan unite(RowSpan o) const {
        if (empty()) return o;
        if (o.empty()) return *this;
        return {std::min(y0, o.y0), std::max(y1, o.y1)};
    }
};

bool row_clear(const uint8_t* p, size_t n) {
    size_t i = 0;
    uint64_t acc = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t v;
        std::memcpy(&v, p + i, 8);
        acc |= v;
    }
    for (; i < n; ++i) acc |= p[i];
    return acc == 0;
}

uint64_t mix(uint64_t h, uint64_t v) { return (h ^ v) * 0x100000001b3ull; }

uint64_t mix_f(uint64_t h, float f) {
    uint32_t bits;
    std::memcpy(&bits, &f, 4);
    return mix(h, bits);
}

} // namespace

struct MetalRenderer::Impl {
    struct Texture {
        id<MTLTexture> tex = nil;
        int      w = 0, h = 0;
        uint64_t used = 0; // last frame that samples it
    };
    struct OverlaySlot {
        id<MTLTexture> tex = nil;
        uint64_t version = 0;
        RowSpan  rows;     // rows that may hold content
    };

    CAMetalLayer* layer = nil;
    id<MTLDevice> device = nil;
    id<MTLCommandQueue> queue = nil;
    id<MTLRenderPipelineState> tile_pipe = nil;
    id<MTLRenderPipelineState> overlay_pipe = nil;
    id<MTLSamplerState> linear = nil;
    id<MTLSamplerState> nearest = nil;
    dispatch_semaphore_t inflight = nil;
    id<MTLCommandBuffer> submitted[kFramesInFlight] = {};
    std::atomic<uint64_t> completed{0};
    uint64_t frame = 0;

    std::vector<Texture>  textures; // tile texture ID - 1
    std::vector<uint32_t> spare;    // IDs free for reuse, their textures kept
    std::vector<uint32_t> retired_scratch;

    std::vector<uint8_t> overlay;   // premultiplied RGBA8 at drawable size
    int      overlay_w = 0, overlay_h = 0;
    uint64_t overlay_key = 0;
    uint64_t overlay_version = 0;
    RowSpan  overlay_rows;
    OverlaySlot slots[kFramesInFlight];

    bool ready = false;

    void wait_frame(uint64_t f) {
        if (f == 0 || completed.load(std::memory_order_acquire) >= f) return;
        id<MTLCommandBuffer> cb = submitted[f % kFramesInFlight];
        if (cb) [cb waitUntilCompleted];
    }

    void wait_idle() {
        for (uint64_t f = frame > kFramesInFlight ? frame - kFramesInFlight + 1 : 1; f <= frame; ++f) wait_frame(f);
    }

    id<MTLTexture> new_texture(int w, int h) {
        MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                     width:static_cast<NSUInteger>(w)
                                                                                    height:static_cast<NSUInteger>(h)
                                                                                 mipmapped:NO];
        d.storageMode = MTLStorageModeShared;
        d.usage = MTLTextureUsageShaderRead;
        d.cpuCacheMode = MTLCPUCacheModeWriteCombined;
        return [device newTextureWithDescriptor:d];
    }

    void retire(TileCache& cache) {
        retired_scratch.clear();
        cache.take_retired_gl_textures(retired_scratch);
        for (uint32_t id : retired_scratch) {
            if (id == 0 || id > textures.size()) continue;
            if (spare.size() >= kMaxSpareTextures) textures[id - 1].tex = nil;
            spare.push_back(id);
        }
    }

    // An ID with a texture of this size, reusing a spare one when possible.
    uint32_t acquire(int w, int h) {
        uint32_t id = 0;
        for (size_t i = spare.size(); i-- > 0;) {
            const Texture& t = textures[spare[i] - 1];
            if (t.tex && t.w == w && t.h == h) {
                id = spare[i];
                spare.erase(spare.begin() + static_cast<std::ptrdiff_t>(i));
                return id;
            }
        }
        if (!spare.empty()) {
            id = spare.back();
            spare.pop_back();
        } else {
            textures.emplace_back();
            id = static_cast<uint32_t>(textures.size());
        }
        Texture& t = textures[id - 1];
        t.tex = new_texture(w, h);
        t.w = w;
        t.h = h;
        return id;
    }

    void upload(Texture& t, const uint8_t* rgba, int stride_px, int x0, int y0, int x1, int y1) {
        if (x1 <= x0 || y1 <= y0) return;
        wait_frame(t.used);
        [t.tex replaceRegion:MTLRegionMake2D(static_cast<NSUInteger>(x0), static_cast<NSUInteger>(y0),
                                             static_cast<NSUInteger>(x1 - x0), static_cast<NSUInteger>(y1 - y0))
                 mipmapLevel:0
                   withBytes:rgba + (static_cast<size_t>(y0) * static_cast<size_t>(stride_px) + static_cast<size_t>(x0)) * 4u
                 bytesPerRow:static_cast<NSUInteger>(stride_px) * 4u];
    }

    // Makes the tile's texture show its pixels; returns it or nil.
    Texture* sync_tile(SurfaceTile& tile) {
        if (tile.gl_tex_id != 0 && tile.gl_tex_id <= textures.size()) {
            Texture& t = textures[tile.gl_tex_id - 1];
            if (t.w != tile.width || t.h != tile.height) {
                wait_frame(t.used);
                t.tex = new_texture(tile.width, tile.height);
                t.w = tile.width;
                t.h = tile.height;
                tile.gl_dirty = true;
            }
        } else {
            tile.gl_tex_id = acquire(tile.width, tile.height);
            tile.gl_dirty = true;
        }
        Texture& t = textures[tile.gl_tex_id - 1];
        if (!t.tex) return nullptr;
        if (tile.gl_dirty) {
            upload(t, tile.rgba.data(), tile.width, 0, 0, tile.width, tile.height);
        } else {
            for (const PixelRect& r : tile.gl_damage.rects()) {
                upload(t, tile.rgba.data(), tile.width, std::max(0, r.x0), std::max(0, r.y0),
                       std::min(tile.width, r.x1), std::min(tile.height, r.y1));
            }
        }
        tile.gl_tex_w = tile.width;
        tile.gl_tex_h = tile.height;
        tile.gl_dirty = false;
        tile.gl_damage.clear();
        return &t;
    }

    void resize_overlay(int w, int h) {
        if (w == overlay_w && h == overlay_h) return;
        wait_idle();
        overlay_w = w;
        overlay_h = h;
        overlay.assign(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u, 0);
        overlay_rows = {};
        overlay_key = 0;
        ++overlay_version;
        for (OverlaySlot& s : slots) {
            s.tex = new_texture(w, h);
            s.version = 0;
            s.rows = {0, h}; // undefined until written
        }
    }

    // Paints sticky, fixed and chrome commands again when they or the view changed.
    void update_overlay(const DisplayList& dl, FontEngine& fonts, const ViewTransform& vt,
                        const std::vector<DrawCmd>& chrome, float scale) {
        uint64_t key = 0xcbf29ce484222325ull;
        for (const DrawCmd& c : chrome) key = hash_draw_cmd(key, c);
        if (!dl.layers.empty()) {
            key = mix(key, reinterpret_cast<uintptr_t>(&dl));
            key = mix(key, dl.generation);
            key = mix_f(key, vt.scroll_x);
            key = mix_f(key, vt.scroll_y);
            key = mix_f(key, vt.zoom);
            key = mix_f(key, vt.overscroll_x);
            key = mix_f(key, vt.overscroll_y);
        }
        key = mix_f(key, vt.chrome_y);
        key = mix_f(key, scale);
        if (key == overlay_key && overlay_version != 0) return;
        overlay_key = key;

        const size_t row_bytes = static_cast<size_t>(overlay_w) * 4u;
        if (!overlay_rows.empty()) {
            std::memset(overlay.data() + static_cast<size_t>(overlay_rows.y0) * row_bytes, 0,
                        static_cast<size_t>(overlay_rows.y1 - overlay_rows.y0) * row_bytes);
        }
        SoftwareRenderer::render_overlays(dl, fonts, vt, chrome, overlay.data(), overlay_w, overlay_h, scale);
        int y0 = 0, y1 = overlay_h;
        while (y0 < y1 && row_clear(overlay.data() + static_cast<size_t>(y0) * row_bytes, row_bytes)) ++y0;
        while (y1 > y0 && row_clear(overlay.data() + static_cast<size_t>(y1 - 1) * row_bytes, row_bytes)) --y1;
        overlay_rows = {y0, y1};
        ++overlay_version;
    }

    // Brings the overlay texture of this frame's slot up to date.
    id<MTLTexture> sync_overlay(OverlaySlot& s) {
        if (s.version != overlay_version) {
            const RowSpan rows = s.rows.unite(overlay_rows);
            if (!rows.empty()) {
                [s.tex replaceRegion:MTLRegionMake2D(0, static_cast<NSUInteger>(rows.y0),
                                                     static_cast<NSUInteger>(overlay_w),
                                                     static_cast<NSUInteger>(rows.y1 - rows.y0))
                         mipmapLevel:0
                           withBytes:overlay.data() + static_cast<size_t>(rows.y0) * static_cast<size_t>(overlay_w) * 4u
                         bytesPerRow:static_cast<NSUInteger>(overlay_w) * 4u];
            }
            s.rows = overlay_rows;
            s.version = overlay_version;
        }
        return s.tex;
    }
};

MetalRenderer::MetalRenderer() : _impl(std::make_unique<Impl>()) {}
MetalRenderer::~MetalRenderer() { shutdown(); }

bool MetalRenderer::init(void* layer_ptr) {
    Impl& m = *_impl;
    if (m.ready) return true;
    if (!layer_ptr) return false;
    m.layer = (__bridge CAMetalLayer*)layer_ptr;
    m.device = m.layer.device ? m.layer.device : MTLCreateSystemDefaultDevice();
    if (!m.device) return false;
    m.layer.device = m.device;
    m.layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    m.layer.framebufferOnly = YES;
    m.layer.opaque = YES;
    m.layer.maximumDrawableCount = kFramesInFlight;
    m.layer.displaySyncEnabled = YES;
    m.layer.presentsWithTransaction = NO;
    CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    m.layer.colorspace = srgb;
    CGColorSpaceRelease(srgb);

    m.queue = [m.device newCommandQueue];
    NSError* err = nil;
    id<MTLLibrary> lib = [m.device newLibraryWithSource:[NSString stringWithUTF8String:kShaderSource]
                                                options:nil
                                                  error:&err];
    if (!lib || !m.queue) {
        if (err) std::fprintf(stderr, "brwsr: Metal shaders: %s\n", err.localizedDescription.UTF8String);
        return false;
    }
    MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [lib newFunctionWithName:@"quad_vertex"];
    pd.fragmentFunction = [lib newFunctionWithName:@"tile_fragment"];
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    m.tile_pipe = [m.device newRenderPipelineStateWithDescriptor:pd error:&err];
    pd.fragmentFunction = [lib newFunctionWithName:@"overlay_fragment"];
    MTLRenderPipelineColorAttachmentDescriptor* ca = pd.colorAttachments[0];
    ca.blendingEnabled = YES;
    ca.sourceRGBBlendFactor = MTLBlendFactorOne;
    ca.sourceAlphaBlendFactor = MTLBlendFactorOne;
    ca.destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    ca.destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    m.overlay_pipe = [m.device newRenderPipelineStateWithDescriptor:pd error:&err];
    if (!m.tile_pipe || !m.overlay_pipe) {
        if (err) std::fprintf(stderr, "brwsr: Metal pipeline: %s\n", err.localizedDescription.UTF8String);
        return false;
    }

    MTLSamplerDescriptor* sd = [MTLSamplerDescriptor new];
    sd.sAddressMode = MTLSamplerAddressModeClampToEdge;
    sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
    sd.minFilter = MTLSamplerMinMagFilterLinear;
    sd.magFilter = MTLSamplerMinMagFilterLinear;
    m.linear = [m.device newSamplerStateWithDescriptor:sd];
    sd.minFilter = MTLSamplerMinMagFilterNearest;
    sd.magFilter = MTLSamplerMinMagFilterNearest;
    m.nearest = [m.device newSamplerStateWithDescriptor:sd];

    m.inflight = dispatch_semaphore_create(kFramesInFlight);
    m.ready = true;
    return true;
}

void MetalRenderer::shutdown() {
    Impl& m = *_impl;
    if (!m.ready) return;
    // Every completion handler has run once all frames are returned.
    for (int i = 0; i < kFramesInFlight; ++i) dispatch_semaphore_wait(m.inflight, DISPATCH_TIME_FOREVER);
    for (int i = 0; i < kFramesInFlight; ++i) dispatch_semaphore_signal(m.inflight);
    for (auto& cb : m.submitted) cb = nil;
    m.textures.clear();
    m.spare.clear();
    for (auto& s : m.slots) s = {};
    m.overlay.clear();
    m.overlay_w = m.overlay_h = 0;
    m.overlay_version = 0;
    m.tile_pipe = m.overlay_pipe = nil;
    m.linear = m.nearest = nil;
    m.queue = nil;
    m.device = nil;
    m.layer = nil;
    m.inflight = nil;
    m.ready = false;
}

float MetalRenderer::pixel_scale() const {
    const Impl& m = *_impl;
    if (!m.layer) return 1.0f;
    return std::max(1.0f, static_cast<float>(m.layer.contentsScale));
}

void MetalRenderer::render_tiled(TileCache& cache, const DisplayList& dl, FontEngine& fonts,
                                 const ViewTransform& vt, int vw, int vh,
                                 const std::vector<DrawCmd>* chrome_override) {
    Impl& m = *_impl;
    if (!m.ready || vw <= 0 || vh <= 0) return;
    @autoreleasepool {
        const float s = pixel_scale();
        const int pw = std::max(1, static_cast<int>(std::lround(static_cast<float>(vw) * s)));
        const int ph = std::max(1, static_cast<int>(std::lround(static_cast<float>(vh) * s)));
        const CGSize want = CGSizeMake(pw, ph);
        if (!CGSizeEqualToSize(m.layer.drawableSize, want)) m.layer.drawableSize = want;

        dispatch_semaphore_wait(m.inflight, DISPATCH_TIME_FOREVER);
        const uint64_t this_frame = ++m.frame;
        m.retire(cache);

        // Same tile selection as GlRenderer::render_tiled, in device pixels.
        const float zoom = std::clamp(vt.zoom, 0.2f, 6.0f);
        const float tscale = std::clamp(vt.tile_scale, 0.2f, 4.0f);
        const float layout_w = (vt.layout_w > 0.0f) ? vt.layout_w : static_cast<float>(vw);
        const int tile_w = std::max(1, static_cast<int>(std::ceil(layout_w * tscale)));
        const float page_h = std::max(1.0f, static_cast<float>(vh) - vt.chrome_y);
        const float vis_css_h = page_h / zoom;
        const bool is_first_paint_top = (vt.scroll_y <= 0.5f && cache.tile_count() == 0);
        const int overscan_budget = (std::fabs(zoom - tscale / s) > 0.01f || is_first_paint_top) ? 0 : 1;
        cache.prepare(dl, fonts, tile_w, vt.scroll_y, vis_css_h, vt.scroll_dir, overscan_budget, tscale);

        const std::vector<DrawCmd>& chrome = chrome_override ? *chrome_override : dl.chrome_cmds;
        m.resize_overlay(pw, ph);
        m.update_overlay(dl, fonts, vt, chrome, s);

        id<CAMetalDrawable> drawable = [m.layer nextDrawable];
        if (!drawable) {
            dispatch_semaphore_signal(m.inflight);
            return;
        }

        MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = drawable.texture;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(dl.clear_color.r / 255.0, dl.clear_color.g / 255.0,
                                                              dl.clear_color.b / 255.0, 1.0);

        id<MTLCommandBuffer> cb = [m.queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        const float size[2] = {static_cast<float>(pw), static_cast<float>(ph)};
        [enc setVertexBytes:size length:sizeof(size) atIndex:1];

        const int clip_y0 = std::clamp(static_cast<int>(std::lround(vt.chrome_y * s)), 0, ph - 1);
        const MTLScissorRect page_clip{0, static_cast<NSUInteger>(clip_y0), static_cast<NSUInteger>(pw),
                                       static_cast<NSUInteger>(ph - clip_y0)};
        [enc setScissorRect:page_clip];
        [enc setRenderPipelineState:m.tile_pipe];

        const float css_y0 = vt.scroll_y - std::max(0.0f, vt.overscroll_y) / zoom;
        const float css_y1 = vt.scroll_y + (page_h - std::min(0.0f, vt.overscroll_y)) / zoom;
        const int first_tile = std::max(0, static_cast<int>(std::floor(css_y0 * tscale / static_cast<float>(TileCache::kTileHeight))));
        const int last_tile = std::max(first_tile, static_cast<int>(std::floor(css_y1 * tscale / static_cast<float>(TileCache::kTileHeight))));
        const float draw_scale = zoom * s / tscale; // device pixels per tile pixel
        const bool one_to_one = std::fabs(draw_scale - 1.0f) < 1e-3f;
        [enc setFragmentSamplerState:(one_to_one ? m.nearest : m.linear) atIndex:0];
        float tx0 = (vt.overscroll_x - vt.scroll_x * zoom) * s;
        if (one_to_one) tx0 = std::round(tx0);

        for (int t = first_tile; t <= last_tile; ++t) {
            SurfaceTile* tile = cache.find_tile(t, dl.generation, tile_w, tscale);
            if (!tile || tile->rgba.empty() || tile->width <= 0 || tile->height <= 0) continue;
            const float doc_y_css = static_cast<float>(t * TileCache::kTileHeight) / tscale;
            float ty = (vt.chrome_y + vt.overscroll_y + (doc_y_css - vt.scroll_y) * zoom) * s;
            if (one_to_one) ty = std::round(ty);
            const float tw = static_cast<float>(tile->width) * draw_scale;
            const float th = static_cast<float>(tile->height) * draw_scale;
            if (ty + th <= static_cast<float>(clip_y0) || ty >= static_cast<float>(ph)) continue;
            Impl::Texture* tex = m.sync_tile(*tile);
            if (!tex) continue;
            tex->used = this_frame;
            const QuadVert q[4] = {
                {tx0, ty, 0.0f, 0.0f}, {tx0 + tw, ty, 1.0f, 0.0f},
                {tx0, ty + th, 0.0f, 1.0f}, {tx0 + tw, ty + th, 1.0f, 1.0f},
            };
            [enc setVertexBytes:q length:sizeof(q) atIndex:0];
            [enc setFragmentTexture:tex->tex atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        }

        Impl::OverlaySlot& slot = m.slots[this_frame % kFramesInFlight];
        id<MTLTexture> over = m.sync_overlay(slot);
        if (!m.overlay_rows.empty()) {
            const float y0 = static_cast<float>(m.overlay_rows.y0);
            const float y1 = static_cast<float>(m.overlay_rows.y1);
            const float v0 = y0 / static_cast<float>(ph), v1 = y1 / static_cast<float>(ph);
            const QuadVert q[4] = {
                {0.0f, y0, 0.0f, v0}, {size[0], y0, 1.0f, v0},
                {0.0f, y1, 0.0f, v1}, {size[0], y1, 1.0f, v1},
            };
            const MTLScissorRect full{0, 0, static_cast<NSUInteger>(pw), static_cast<NSUInteger>(ph)};
            [enc setScissorRect:full];
            [enc setRenderPipelineState:m.overlay_pipe];
            [enc setFragmentSamplerState:m.nearest atIndex:0];
            [enc setVertexBytes:q length:sizeof(q) atIndex:0];
            [enc setFragmentTexture:over atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        }
        [enc endEncoding];

        [cb presentDrawable:drawable];
        Impl* mp = &m;
        dispatch_semaphore_t sem = m.inflight;
        [cb addCompletedHandler:^(id<MTLCommandBuffer>) {
            uint64_t prev = mp->completed.load(std::memory_order_relaxed);
            while (prev < this_frame &&
                   !mp->completed.compare_exchange_weak(prev, this_frame, std::memory_order_release)) {}
            dispatch_semaphore_signal(sem);
        }];
        m.submitted[this_frame % kFramesInFlight] = cb;
        [cb commit];
    }
}

} // namespace brwsr
