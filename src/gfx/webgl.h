// Hardware-accelerated WebGL 1.0 & 2.0 rendering context (EGL/GLES3, krnl GL3.3+, and software fallback)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "gfx/image.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace brwsr {

struct WebGLActiveInfo {
    std::string name;
    int size = 0;
    uint32_t type = 0;
};

struct WebGLShaderPrecisionFormat {
    int range_min = 0;
    int range_max = 0;
    int precision = 0;
};

class WebGLContext {
public:
    WebGLContext(int w = 300, int h = 150, bool webgl2 = false);
    ~WebGLContext();

    WebGLContext(const WebGLContext&) = delete;
    WebGLContext& operator=(const WebGLContext&) = delete;

    // Lifecycle & context info
    void resize(int w, int h);
    int width() const { return _w; }
    int height() const { return _h; }
    bool is_webgl2() const { return _webgl2; }
    bool is_hw_accelerated() const { return _is_hw; }
    uint32_t hw_color_texture() const;
    const std::shared_ptr<Image>& image() const;
    void sync_readback() const;
    void begin_batch();
    void end_batch();
    bool in_batch() const { return _batch_depth > 0; }
    uint32_t get_error();
    std::vector<std::string> get_supported_extensions() const;
    std::string get_string_param(uint32_t pname) const;
    bool get_int_param(uint32_t pname, int out[4], int& count) const;
    bool get_float_param(uint32_t pname, float out[4], int& count) const;
    bool is_enabled(uint32_t cap) const;

    // Viewport, scissor & clearing
    void viewport(int x, int y, int w, int h);
    void scissor(int x, int y, int w, int h);
    void clear_color(float r, float g, float b, float a);
    void clear_depth(float d);
    void clear_stencil(int s);
    void clear(uint32_t mask);
    void clear_buffer_fv(uint32_t buffer, int drawbuffer, const float* values);
    void clear_buffer_iv(uint32_t buffer, int drawbuffer, const int32_t* values);
    void clear_buffer_uiv(uint32_t buffer, int drawbuffer, const uint32_t* values);
    void clear_buffer_fi(uint32_t buffer, int drawbuffer, float depth, int stencil);

    // State
    void enable(uint32_t cap);
    void disable(uint32_t cap);
    void blend_func(uint32_t sfactor, uint32_t dfactor);
    void blend_func_separate(uint32_t src_rgb, uint32_t dst_rgb, uint32_t src_alpha, uint32_t dst_alpha);
    void blend_equation(uint32_t mode);
    void blend_equation_separate(uint32_t mode_rgb, uint32_t mode_alpha);
    void blend_color(float r, float g, float b, float a);
    void depth_func(uint32_t func);
    void depth_mask(bool flag);
    void depth_range(float znear, float zfar);
    void color_mask(bool r, bool g, bool b, bool a);
    void cull_face(uint32_t mode);
    void front_face(uint32_t mode);
    void line_width(float width);
    void polygon_offset(float factor, float units);
    void stencil_func(uint32_t func, int ref, uint32_t mask);
    void stencil_func_separate(uint32_t face, uint32_t func, int ref, uint32_t mask);
    void stencil_op(uint32_t fail, uint32_t zfail, uint32_t zpass);
    void stencil_op_separate(uint32_t face, uint32_t fail, uint32_t zfail, uint32_t zpass);
    void stencil_mask(uint32_t mask);
    void stencil_mask_separate(uint32_t face, uint32_t mask);
    void sample_coverage(float value, bool invert);
    void hint(uint32_t target, uint32_t mode);
    void flush();
    void finish();

    // Buffers & VAOs
    uint32_t create_buffer();
    void delete_buffer(uint32_t id);
    void bind_buffer(uint32_t target, uint32_t id);
    void buffer_data(uint32_t target, const uint8_t* data, size_t len, uint32_t usage = 0x88E4u);
    void buffer_sub_data(uint32_t target, int64_t offset, const uint8_t* data, size_t len);
    void bind_buffer_base(uint32_t target, uint32_t index, uint32_t buffer);
    void bind_buffer_range(uint32_t target, uint32_t index, uint32_t buffer, int64_t offset, int64_t size);
    void copy_buffer_sub_data(uint32_t read_target, uint32_t write_target,
                              int64_t read_offset, int64_t write_offset, int64_t size);

    uint32_t create_vertex_array();
    void delete_vertex_array(uint32_t id);
    void bind_vertex_array(uint32_t id);

    // Shaders & Programs
    uint32_t create_shader(uint32_t type);
    void delete_shader(uint32_t id);
    void shader_source(uint32_t id, std::string_view src);
    bool compile_shader(uint32_t id);
    int get_shader_param(uint32_t id, uint32_t pname) const;
    std::string get_shader_info_log(uint32_t id) const;
    WebGLShaderPrecisionFormat get_shader_precision_format(uint32_t shader_type, uint32_t precision_type) const;

    uint32_t create_program();
    void delete_program(uint32_t prog);
    void attach_shader(uint32_t prog, uint32_t shader);
    void detach_shader(uint32_t prog, uint32_t shader);
    bool link_program(uint32_t prog);
    void validate_program(uint32_t prog);
    void use_program(uint32_t prog);
    int get_program_param(uint32_t prog, uint32_t pname) const;
    std::string get_program_info_log(uint32_t prog) const;
    void bind_attrib_location(uint32_t prog, uint32_t index, std::string_view name);
    int get_attrib_location(uint32_t prog, std::string_view name) const;
    int get_uniform_location(uint32_t prog, std::string_view name) const;
    bool get_active_attrib(uint32_t prog, uint32_t index, WebGLActiveInfo& out) const;
    bool get_active_uniform(uint32_t prog, uint32_t index, WebGLActiveInfo& out) const;
    uint32_t get_uniform_block_index(uint32_t prog, std::string_view name) const;
    void uniform_block_binding(uint32_t prog, uint32_t block_index, uint32_t binding_point);
    int get_active_uniform_block_param(uint32_t prog, uint32_t block_index, uint32_t pname) const;

    // Vertex attributes
    void enable_vertex_attrib_array(int loc);
    void disable_vertex_attrib_array(int loc);
    void vertex_attrib_pointer(int loc, int size, uint32_t type, bool normalized, int stride, int offset);
    void vertex_attrib_i_pointer(int loc, int size, uint32_t type, int stride, int offset);
    void vertex_attrib_divisor(int loc, uint32_t divisor);
    void vertex_attrib_f(int loc, int count, float x, float y = 0.0f, float z = 0.0f, float w = 1.0f);

    // Uniforms
    void uniform_f(int loc, int count, float x, float y = 0.0f, float z = 0.0f, float w = 1.0f);
    // count = number of vectors (each of comps floats)
    void uniform_fv(int loc, int comps, const float* data, size_t count);
    void uniform_i(int loc, int v);
    void uniform_i(int loc, int count, int x, int y, int z, int w);
    // count = number of vectors (each of comps ints)
    void uniform_iv(int loc, int comps, const int32_t* data, size_t count);
    void uniform_uiv(int loc, int comps, const uint32_t* data, size_t count);
    void uniform_mat4(int loc, const float m[16], bool transpose = false);
    // mat_count = number of cols x rows matrices
    void uniform_mat(int loc, int cols, int rows, const float* data, size_t mat_count, bool transpose = false);

    // Textures, Samplers & PixelStore
    uint32_t create_texture();
    void delete_texture(uint32_t id);
    void bind_texture(uint32_t target, uint32_t id);
    void active_texture(uint32_t texture);
    void pixel_store_i(uint32_t pname, int param);
    // UNPACK_FLIP_Y_WEBGL and UNPACK_PREMULTIPLY_ALPHA_WEBGL; gives the former ones
    std::pair<bool, bool> set_unpack_flags(bool flip, bool premultiply) {
        return {std::exchange(_unpack_flip_y, flip), std::exchange(_unpack_premultiply_alpha, premultiply)};
    }
    bool has_pixel_unpack_buffer() const { return _bound_pixel_unpack_buf != 0; }
    bool has_pixel_pack_buffer() const { return _bound_pixel_pack_buf != 0; }
    void tex_image_2d(int w, int h, const uint8_t* rgba, size_t len);
    void tex_image_2d_full(uint32_t target, int level, uint32_t internalformat, int w, int h, int border,
                           uint32_t format, uint32_t type, const uint8_t* data, size_t len);
    void tex_sub_image_2d(uint32_t target, int level, int xoff, int yoff, int w, int h,
                          uint32_t format, uint32_t type, const uint8_t* data, size_t len);
    void tex_storage_2d(uint32_t target, int levels, uint32_t internalformat, int w, int h);
    void tex_storage_3d(uint32_t target, int levels, uint32_t internalformat, int w, int h, int depth);
    void tex_image_3d(uint32_t target, int level, uint32_t internalformat, int w, int h, int depth, int border,
                      uint32_t format, uint32_t type, const uint8_t* data, size_t len);
    void tex_sub_image_3d(uint32_t target, int level, int xoff, int yoff, int zoff, int w, int h, int depth,
                          uint32_t format, uint32_t type, const uint8_t* data, size_t len);
    void compressed_tex_image_2d(uint32_t target, int level, uint32_t internalformat, int w, int h, int border,
                                 const uint8_t* data, size_t len);
    void copy_tex_image_2d(uint32_t target, int level, uint32_t internalformat, int x, int y, int w, int h, int border);
    void copy_tex_sub_image_2d(uint32_t target, int level, int xoff, int yoff, int x, int y, int w, int h);
    void tex_parameter_i(uint32_t target, uint32_t pname, int param);
    void tex_parameter_f(uint32_t target, uint32_t pname, float param);
    void generate_mipmap(uint32_t target);

    uint32_t create_sampler();
    void delete_sampler(uint32_t id);
    void bind_sampler(uint32_t unit, uint32_t sampler);
    void sampler_parameter_i(uint32_t sampler, uint32_t pname, int param);
    void sampler_parameter_f(uint32_t sampler, uint32_t pname, float param);

    // Framebuffers & Renderbuffers
    uint32_t create_framebuffer();
    void delete_framebuffer(uint32_t id);
    void bind_framebuffer(uint32_t target, uint32_t id);
    void framebuffer_texture_2d(uint32_t target, uint32_t attachment, uint32_t textarget, uint32_t texture, int level);
    void framebuffer_texture_layer(uint32_t target, uint32_t attachment, uint32_t texture, int level, int layer);
    void framebuffer_renderbuffer(uint32_t target, uint32_t attachment, uint32_t rbtarget, uint32_t renderbuffer);
    uint32_t check_framebuffer_status(uint32_t target);
    void blit_framebuffer(int sx0, int sy0, int sx1, int sy1, int dx0, int dy0, int dx1, int dy1,
                          uint32_t mask, uint32_t filter);
    void draw_buffers(const uint32_t* bufs, size_t count);
    void read_buffer(uint32_t mode);
    void invalidate_framebuffer(uint32_t target, const uint32_t* attachments, size_t count);

    uint32_t create_renderbuffer();
    void delete_renderbuffer(uint32_t id);
    void bind_renderbuffer(uint32_t target, uint32_t id);
    void renderbuffer_storage(uint32_t target, uint32_t internalformat, int w, int h);
    void renderbuffer_storage_multisample(uint32_t target, int samples, uint32_t internalformat, int w, int h);

    // Drawing & readback
    void draw_arrays(uint32_t mode, int first, int count);
    void draw_elements(uint32_t mode, int count, uint32_t type, int offset);
    void draw_arrays_instanced(uint32_t mode, int first, int count, int instance_count);
    void draw_elements_instanced(uint32_t mode, int count, uint32_t type, int offset, int instance_count);
    void draw_range_elements(uint32_t mode, uint32_t start, uint32_t end, int count, uint32_t type, int offset);
    void read_pixels(int x, int y, int w, int h, std::vector<uint8_t>& out_rgba) const;
    void read_pixels_full(int x, int y, int w, int h, uint32_t format, uint32_t type,
                          uint8_t* out, size_t out_len) const;

    // Queries & Sync
    uint32_t create_query();
    void delete_query(uint32_t id);
    void begin_query(uint32_t target, uint32_t id);
    void end_query(uint32_t target);
    uint32_t get_query_param(uint32_t id, uint32_t pname) const;

    uint32_t fence_sync(uint32_t condition, uint32_t flags);
    void delete_sync(uint32_t id);
    uint32_t client_wait_sync(uint32_t id, uint32_t flags, uint64_t timeout_ns);
    int get_sync_param(uint32_t id, uint32_t pname) const;

private:
    struct HwState;

    // Software fallback structures
    struct Buffer {
        std::vector<uint8_t> data;
    };
    struct Shader {
        uint32_t type = 0;
        std::string source;
        bool compiled = false;
    };
    struct UniformSlot {
        std::string name;
        std::string glsl_type;
        float vec[4] = {1, 1, 1, 1};
        float mat4[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
        int ival = 0;
        bool is_mat4 = false;
        bool is_color = false;
        bool is_set = false;
    };
    struct Program {
        uint32_t vs = 0;
        uint32_t fs = 0;
        bool linked = false;
        std::vector<std::string> attribs;
        std::vector<UniformSlot> uniforms;
        int pos_attr = -1;
        int color_attr = -1;
        int uv_attr = -1;
        int mat_uni = -1;
        int color_uni = -1;
        int tex_uni = -1;
        bool has_const_color = false;
        float const_color[4] = {1, 1, 1, 1};
    };
    struct AttribBinding {
        bool enabled = false;
        uint32_t buffer_id = 0;
        int size = 4;
        uint32_t type = 0x1406; // GL_FLOAT
        bool normalized = false;
        int stride = 0;
        int offset = 0;
    };
    struct Texture {
        int w = 0, h = 0;
        std::vector<uint8_t> rgba;
    };
    struct Vertex {
        float x = 0, y = 0, z = 0, w = 1;
        float r = 1, g = 1, b = 1, a = 1;
        float u = 0, v = 0;
    };

    bool init_hw_backend(bool want_webgl2);
    void destroy_hw_backend();
    void resize_hw_fbo(int w, int h);

    // Software fallback helpers
    Vertex fetch_vertex(const Program& prog, uint32_t index) const;
    void read_attrib_vec4(int loc, uint32_t index, float out[4]) const;
    void plot_fragment(int px, int py, float z, float r, float g, float b, float a);
    void raster_triangle(const Vertex& v0, const Vertex& v1, const Vertex& v2, const Texture* tex);
    void raster_line(const Vertex& v0, const Vertex& v1, const Texture* tex);
    void draw_vertex_list(uint32_t mode, const std::vector<Vertex>& verts);

    int _w = 300;
    int _h = 150;
    bool _webgl2 = false;
    bool _is_hw = false;
    int _batch_depth = 0;
    mutable bool _dirty_readback = false;
    std::shared_ptr<Image> _img;
    std::vector<float> _depth;
    std::unique_ptr<HwState> _hw;

    // Shared tracked state (used by software fallback, queries, and krnl state restoration)
    int _vp_x = 0, _vp_y = 0, _vp_w = 300, _vp_h = 150;
    int _sc_x = 0, _sc_y = 0, _sc_w = 300, _sc_h = 150;
    float _clear_rgba[4] = {0, 0, 0, 0};
    float _clear_depth = 1.0f;
    int _clear_stencil = 0;
    bool _depth_test = false;
    bool _blend = false;
    bool _scissor_test = false;
    bool _stencil_test = false;
    bool _cull_face = false;
    bool _dither = true;
    bool _polygon_offset_fill = false;
    bool _sample_alpha_to_coverage = false;
    bool _sample_coverage_cap = false;
    bool _rasterizer_discard = false;
    uint32_t _blend_src = 1; // GL_ONE
    uint32_t _blend_dst = 0; // GL_ZERO
    uint32_t _depth_func = 0x0201; // GL_LESS
    bool _color_mask[4] = {true, true, true, true};
    bool _depth_mask = true;
    float _blend_color[4] = {0, 0, 0, 0};
    float _depth_range[2] = {0.0f, 1.0f};
    float _line_width = 1.0f;
    float _poly_offset_factor = 0.0f;
    float _poly_offset_units = 0.0f;
    float _sample_cov_val = 1.0f;

    // Pixel store state (WebGL-specific & standard)
    bool _unpack_flip_y = false;
    bool _unpack_premultiply_alpha = false;
    int _unpack_colorspace_conv = 0x9244; // BROWSER_DEFAULT_WEBGL
    int _unpack_alignment = 4;
    int _pack_alignment = 4;
    int _pack_row_length = 0;
    int _pack_skip_rows = 0;
    int _pack_skip_pixels = 0;
    int _unpack_row_length = 0;
    int _unpack_skip_rows = 0;
    int _unpack_skip_pixels = 0;
    int _unpack_image_height = 0;
    int _unpack_skip_images = 0;

    // Handle generator & current WebGL bindings
    uint32_t _next_id = 1;
    uint32_t _bound_array_buf = 0;
    uint32_t _bound_elem_buf = 0;
    uint32_t _bound_pixel_unpack_buf = 0;
    uint32_t _bound_pixel_pack_buf = 0;
    uint32_t _bound_program = 0;
    uint32_t _bound_texture = 0;
    uint32_t _bound_vao = 0;
    uint32_t _bound_draw_fbo = 0;
    uint32_t _bound_read_fbo = 0;
    uint32_t _bound_rbo = 0;
    uint32_t _active_tex_unit = 0;
    mutable uint32_t _sw_error = 0;

    // Software fallback object stores
    std::unordered_map<uint32_t, Buffer> _buffers;
    std::unordered_map<uint32_t, Shader> _shaders;
    std::unordered_map<uint32_t, Program> _programs;
    std::unordered_map<uint32_t, Texture> _textures;
    std::array<AttribBinding, 16> _attribs;
};

} // namespace brwsr
