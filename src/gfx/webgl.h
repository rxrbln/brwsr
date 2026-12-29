// Software/offscreen WebGL 1.0 rendering context (RGBA8 framebuffer + depth buffer, big-endian safe)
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
#include <vector>

namespace brwsr {

class WebGLContext {
public:
    WebGLContext(int w = 300, int h = 150);

    void resize(int w, int h);
    int width() const { return _w; }
    int height() const { return _h; }
    const std::shared_ptr<Image>& image() const { return _img; }

    // Viewport & clearing
    void viewport(int x, int y, int w, int h);
    void scissor(int x, int y, int w, int h);
    void clear_color(float r, float g, float b, float a);
    void clear_depth(float d);
    void clear(uint32_t mask);

    // State
    void enable(uint32_t cap);
    void disable(uint32_t cap);
    void blend_func(uint32_t sfactor, uint32_t dfactor);
    void depth_func(uint32_t func);

    // Buffers
    uint32_t create_buffer();
    void delete_buffer(uint32_t id);
    void bind_buffer(uint32_t target, uint32_t id);
    void buffer_data(uint32_t target, const uint8_t* data, size_t len);

    // Shaders & Programs
    uint32_t create_shader(uint32_t type);
    void shader_source(uint32_t id, std::string_view src);
    bool compile_shader(uint32_t id);
    uint32_t create_program();
    void attach_shader(uint32_t prog, uint32_t shader);
    bool link_program(uint32_t prog);
    void use_program(uint32_t prog);
    int get_attrib_location(uint32_t prog, std::string_view name) const;
    int get_uniform_location(uint32_t prog, std::string_view name) const;

    // Vertex attributes
    void enable_vertex_attrib_array(int loc);
    void disable_vertex_attrib_array(int loc);
    void vertex_attrib_pointer(int loc, int size, uint32_t type, bool normalized, int stride, int offset);

    // Uniforms
    void uniform_f(int loc, int count, float x, float y, float z, float w);
    void uniform_i(int loc, int v);
    void uniform_mat4(int loc, const float m[16], bool transpose = false);

    // Textures
    uint32_t create_texture();
    void bind_texture(uint32_t target, uint32_t id);
    void tex_image_2d(int w, int h, const uint8_t* rgba, size_t len);

    // Drawing & readback
    void draw_arrays(uint32_t mode, int first, int count);
    void draw_elements(uint32_t mode, int count, uint32_t type, int offset);
    void read_pixels(int x, int y, int w, int h, std::vector<uint8_t>& out_rgba) const;

private:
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

    Vertex fetch_vertex(const Program& prog, int index) const;
    void read_attrib_vec4(int loc, int index, float out[4]) const;
    void plot_fragment(int px, int py, float z, float r, float g, float b, float a);
    void raster_triangle(const Vertex& v0, const Vertex& v1, const Vertex& v2, const Texture* tex);
    void raster_line(const Vertex& v0, const Vertex& v1, const Texture* tex);
    void draw_vertex_list(uint32_t mode, const std::vector<Vertex>& verts);

    int _w = 300;
    int _h = 150;
    std::shared_ptr<Image> _img;
    std::vector<float> _depth;

    int _vp_x = 0, _vp_y = 0, _vp_w = 300, _vp_h = 150;
    int _sc_x = 0, _sc_y = 0, _sc_w = 300, _sc_h = 150;
    float _clear_rgba[4] = {0, 0, 0, 0};
    float _clear_depth = 1.0f;
    bool _depth_test = false;
    bool _blend = false;
    bool _scissor_test = false;
    uint32_t _blend_src = 1; // GL_ONE
    uint32_t _blend_dst = 0; // GL_ZERO
    uint32_t _depth_func = 0x0201; // GL_LESS

    uint32_t _next_id = 1;
    uint32_t _bound_array_buf = 0;
    uint32_t _bound_elem_buf = 0;
    uint32_t _bound_program = 0;
    uint32_t _bound_texture = 0;

    std::unordered_map<uint32_t, Buffer> _buffers;
    std::unordered_map<uint32_t, Shader> _shaders;
    std::unordered_map<uint32_t, Program> _programs;
    std::unordered_map<uint32_t, Texture> _textures;
    std::array<AttribBinding, 16> _attribs;
};

} // namespace brwsr
