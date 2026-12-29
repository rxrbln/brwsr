// Software/offscreen WebGL 1.0 rendering context (RGBA8 framebuffer + depth buffer, big-endian safe)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/webgl.h"

#include "core/str.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace brwsr {

namespace {

constexpr uint32_t kGlColorBufferBit = 0x00004000u;
constexpr uint32_t kGlDepthBufferBit = 0x00000100u;
constexpr uint32_t kGlArrayBuffer    = 0x8892u;
constexpr uint32_t kGlElemArrayBuf   = 0x8893u;
constexpr uint32_t kGlDepthTest      = 0x0B71u;
constexpr uint32_t kGlBlend          = 0x0BE2u;
constexpr uint32_t kGlScissorTest    = 0x0C11u;
constexpr uint32_t kGlPoints         = 0x0000u;
constexpr uint32_t kGlLines          = 0x0001u;
constexpr uint32_t kGlLineStrip      = 0x0003u;
constexpr uint32_t kGlTriangles      = 0x0004u;
constexpr uint32_t kGlTriangleStrip  = 0x0005u;
constexpr uint32_t kGlTriangleFan    = 0x0006u;
constexpr uint32_t kGlByte           = 0x1400u;
constexpr uint32_t kGlUnsignedByte   = 0x1401u;
constexpr uint32_t kGlShort          = 0x1402u;
constexpr uint32_t kGlUnsignedShort  = 0x1403u;
constexpr uint32_t kGlUnsignedInt    = 0x1405u;
constexpr uint32_t kGlFloat          = 0x1406u;

inline uint8_t f_to_u8(float v) {
    float c = std::clamp(v, 0.0f, 1.0f);
    return static_cast<uint8_t>(std::lround(c * 255.0f));
}

void parse_glsl_decls(const std::string& src, const char* qualifier,
                      std::vector<std::pair<std::string, std::string>>& out) {
    size_t pos = 0;
    const size_t qlen = std::strlen(qualifier);
    while ((pos = src.find(qualifier, pos)) != std::string::npos) {
        bool ok_before = (pos == 0) || (!std::isalnum(static_cast<unsigned char>(src[pos - 1])) && src[pos - 1] != '_');
        pos += qlen;
        if (!ok_before || pos >= src.size() || !std::isspace(static_cast<unsigned char>(src[pos]))) continue;
        while (pos < src.size() && std::isspace(static_cast<unsigned char>(src[pos]))) ++pos;
        // Skip precision qualifiers (lowp/mediump/highp)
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

} // namespace

WebGLContext::WebGLContext(int w, int h) {
    resize(w, h);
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
}

void WebGLContext::viewport(int x, int y, int w, int h) {
    _vp_x = x; _vp_y = y;
    _vp_w = std::max(1, w);
    _vp_h = std::max(1, h);
}

void WebGLContext::scissor(int x, int y, int w, int h) {
    _sc_x = x; _sc_y = y;
    _sc_w = std::max(0, w);
    _sc_h = std::max(0, h);
}

void WebGLContext::clear_color(float r, float g, float b, float a) {
    _clear_rgba[0] = r; _clear_rgba[1] = g; _clear_rgba[2] = b; _clear_rgba[3] = a;
}

void WebGLContext::clear_depth(float d) {
    _clear_depth = std::clamp(d, 0.0f, 1.0f);
}

void WebGLContext::clear(uint32_t mask) {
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
}

void WebGLContext::enable(uint32_t cap) {
    if (cap == kGlDepthTest) _depth_test = true;
    else if (cap == kGlBlend) _blend = true;
    else if (cap == kGlScissorTest) _scissor_test = true;
}

void WebGLContext::disable(uint32_t cap) {
    if (cap == kGlDepthTest) _depth_test = false;
    else if (cap == kGlBlend) _blend = false;
    else if (cap == kGlScissorTest) _scissor_test = false;
}

void WebGLContext::blend_func(uint32_t sfactor, uint32_t dfactor) {
    _blend_src = sfactor;
    _blend_dst = dfactor;
}

void WebGLContext::depth_func(uint32_t func) {
    _depth_func = func;
}

uint32_t WebGLContext::create_buffer() {
    uint32_t id = _next_id++;
    _buffers[id] = Buffer{};
    return id;
}

void WebGLContext::delete_buffer(uint32_t id) {
    _buffers.erase(id);
    if (_bound_array_buf == id) _bound_array_buf = 0;
    if (_bound_elem_buf == id) _bound_elem_buf = 0;
}

void WebGLContext::bind_buffer(uint32_t target, uint32_t id) {
    if (target == kGlArrayBuffer) _bound_array_buf = id;
    else if (target == kGlElemArrayBuf) _bound_elem_buf = id;
}

void WebGLContext::buffer_data(uint32_t target, const uint8_t* data, size_t len) {
    uint32_t id = (target == kGlElemArrayBuf) ? _bound_elem_buf : _bound_array_buf;
    auto it = _buffers.find(id);
    if (it == _buffers.end()) return;
    if (data && len > 0) it->second.data.assign(data, data + len);
    else it->second.data.clear();
}

uint32_t WebGLContext::create_shader(uint32_t type) {
    uint32_t id = _next_id++;
    Shader s;
    s.type = type;
    _shaders[id] = std::move(s);
    return id;
}

void WebGLContext::shader_source(uint32_t id, std::string_view src) {
    auto it = _shaders.find(id);
    if (it != _shaders.end()) it->second.source.assign(src);
}

bool WebGLContext::compile_shader(uint32_t id) {
    auto it = _shaders.find(id);
    if (it == _shaders.end()) return false;
    it->second.compiled = !it->second.source.empty();
    return it->second.compiled;
}

uint32_t WebGLContext::create_program() {
    uint32_t id = _next_id++;
    _programs[id] = Program{};
    return id;
}

void WebGLContext::attach_shader(uint32_t prog, uint32_t shader) {
    auto pit = _programs.find(prog);
    auto sit = _shaders.find(shader);
    if (pit == _programs.end() || sit == _shaders.end()) return;
    if (sit->second.type == 0x8B31u) pit->second.vs = shader;
    else if (sit->second.type == 0x8B30u) pit->second.fs = shader;
}

bool WebGLContext::link_program(uint32_t prog) {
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

void WebGLContext::use_program(uint32_t prog) {
    _bound_program = prog;
}

int WebGLContext::get_attrib_location(uint32_t prog, std::string_view name) const {
    auto it = _programs.find(prog);
    if (it == _programs.end()) return -1;
    for (size_t i = 0; i < it->second.attribs.size(); ++i) {
        if (it->second.attribs[i] == name) return static_cast<int>(i);
    }
    return -1;
}

int WebGLContext::get_uniform_location(uint32_t prog, std::string_view name) const {
    auto it = _programs.find(prog);
    if (it == _programs.end()) return -1;
    for (size_t i = 0; i < it->second.uniforms.size(); ++i) {
        if (it->second.uniforms[i].name == name) return static_cast<int>(i);
    }
    return -1;
}

void WebGLContext::enable_vertex_attrib_array(int loc) {
    if (loc >= 0 && loc < 16) _attribs[static_cast<size_t>(loc)].enabled = true;
}

void WebGLContext::disable_vertex_attrib_array(int loc) {
    if (loc >= 0 && loc < 16) _attribs[static_cast<size_t>(loc)].enabled = false;
}

void WebGLContext::vertex_attrib_pointer(int loc, int size, uint32_t type, bool normalized, int stride, int offset) {
    if (loc < 0 || loc >= 16) return;
    auto& a = _attribs[static_cast<size_t>(loc)];
    a.buffer_id = _bound_array_buf;
    a.size = std::clamp(size, 1, 4);
    a.type = type;
    a.normalized = normalized;
    a.stride = std::max(0, stride);
    a.offset = std::max(0, offset);
}

void WebGLContext::uniform_f(int loc, int count, float x, float y, float z, float w) {
    auto pit = _programs.find(_bound_program);
    if (pit == _programs.end() || loc < 0 || static_cast<size_t>(loc) >= pit->second.uniforms.size()) return;
    auto& u = pit->second.uniforms[static_cast<size_t>(loc)];
    u.vec[0] = x;
    u.vec[1] = (count >= 2) ? y : 0.0f;
    u.vec[2] = (count >= 3) ? z : 0.0f;
    u.vec[3] = (count >= 4) ? w : 1.0f;
    u.is_set = true;
}

void WebGLContext::uniform_i(int loc, int v) {
    auto pit = _programs.find(_bound_program);
    if (pit == _programs.end() || loc < 0 || static_cast<size_t>(loc) >= pit->second.uniforms.size()) return;
    pit->second.uniforms[static_cast<size_t>(loc)].ival = v;
    pit->second.uniforms[static_cast<size_t>(loc)].is_set = true;
}

void WebGLContext::uniform_mat4(int loc, const float m[16], bool transpose) {
    auto pit = _programs.find(_bound_program);
    if (pit == _programs.end() || !m || loc < 0 || static_cast<size_t>(loc) >= pit->second.uniforms.size()) return;
    auto& u = pit->second.uniforms[static_cast<size_t>(loc)];
    if (!transpose) {
        std::memcpy(u.mat4, m, 16 * sizeof(float));
    } else {
        for (int r = 0; r < 4; ++r)
            for (int c = 0; c < 4; ++c)
                u.mat4[c * 4 + r] = m[r * 4 + c];
    }
    u.is_set = true;
}

uint32_t WebGLContext::create_texture() {
    uint32_t id = _next_id++;
    _textures[id] = Texture{};
    return id;
}

void WebGLContext::bind_texture(uint32_t, uint32_t id) {
    _bound_texture = id;
}

void WebGLContext::tex_image_2d(int w, int h, const uint8_t* rgba, size_t len) {
    auto it = _textures.find(_bound_texture);
    if (it == _textures.end() || w <= 0 || h <= 0) return;
    const size_t need = static_cast<size_t>(w) * static_cast<size_t>(h) * 4u;
    it->second.w = w;
    it->second.h = h;
    it->second.rgba.assign(need, 255);
    if (rgba && len > 0) std::memcpy(it->second.rgba.data(), rgba, std::min(need, len));
}

void WebGLContext::read_attrib_vec4(int loc, int index, float out[4]) const {
    out[0] = 0; out[1] = 0; out[2] = 0; out[3] = 1;
    if (loc < 0 || loc >= 16) return;
    const auto& a = _attribs[static_cast<size_t>(loc)];
    if (!a.enabled) return;
    auto bit = _buffers.find(a.buffer_id);
    if (bit == _buffers.end()) return;
    const auto& buf = bit->second.data;

    size_t comp_sz = 4;
    if (a.type == kGlUnsignedByte || a.type == kGlByte) comp_sz = 1;
    else if (a.type == kGlUnsignedShort || a.type == kGlShort) comp_sz = 2;

    const size_t stride = a.stride > 0 ? static_cast<size_t>(a.stride) : (static_cast<size_t>(a.size) * comp_sz);
    const size_t base = static_cast<size_t>(a.offset) + static_cast<size_t>(index) * stride;

    for (int c = 0; c < a.size; ++c) {
        size_t off = base + static_cast<size_t>(c) * comp_sz;
        if (off + comp_sz > buf.size()) break;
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

WebGLContext::Vertex WebGLContext::fetch_vertex(const Program& prog, int index) const {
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

    // OpenGL NDC [-1..1] -> Canvas pixel coords (Y flipped so +1 is top)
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
        _depth[idx] = z;
    }

    uint8_t* dst = _img->rgba.data() + idx * 4u;
    if (_blend && _blend_src == 0x0302u && _blend_dst == 0x0303u) { // SRC_ALPHA, ONE_MINUS_SRC_ALPHA
        float sa = std::clamp(a, 0.0f, 1.0f);
        float da = 1.0f - sa;
        dst[0] = f_to_u8(r * sa + (dst[0] / 255.0f) * da);
        dst[1] = f_to_u8(g * sa + (dst[1] / 255.0f) * da);
        dst[2] = f_to_u8(b * sa + (dst[2] / 255.0f) * da);
        dst[3] = f_to_u8(sa + (dst[3] / 255.0f) * da);
    } else {
        dst[0] = f_to_u8(r);
        dst[1] = f_to_u8(g);
        dst[2] = f_to_u8(b);
        dst[3] = f_to_u8(a);
    }
}

void WebGLContext::raster_triangle(const Vertex& v0, const Vertex& v1, const Vertex& v2, const Texture* tex) {
    float min_xf = std::min({v0.x, v1.x, v2.x});
    float max_xf = std::max({v0.x, v1.x, v2.x});
    float min_yf = std::min({v0.y, v1.y, v2.y});
    float max_yf = std::max({v0.y, v1.y, v2.y});

    int x0 = std::max(0, static_cast<int>(std::floor(min_xf)));
    int x1 = std::min(_w - 1, static_cast<int>(std::ceil(max_xf)));
    int y0 = std::max(0, static_cast<int>(std::floor(min_yf)));
    int y1 = std::min(_h - 1, static_cast<int>(std::ceil(max_yf)));

    auto edge = [](float ax, float ay, float bx, float by, float px, float py) {
        return (px - ax) * (by - ay) - (py - ay) * (bx - ax);
    };
    float area = edge(v0.x, v0.y, v1.x, v1.y, v2.x, v2.y);
    if (std::fabs(area) < 1e-5f) return;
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

            if (tex && tex->w > 0 && tex->h > 0) {
                float u = std::clamp(w0 * v0.u + w1 * v1.u + w2 * v2.u, 0.0f, 1.0f);
                float tv = std::clamp(w0 * v0.v + w1 * v1.v + w2 * v2.v, 0.0f, 1.0f);
                int tx = std::min(tex->w - 1, static_cast<int>(u * tex->w));
                int ty = std::min(tex->h - 1, static_cast<int>(tv * tex->h));
                const uint8_t* tp = tex->rgba.data() + (static_cast<size_t>(ty) * tex->w + tx) * 4u;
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

void WebGLContext::draw_arrays(uint32_t mode, int first, int count) {
    auto pit = _programs.find(_bound_program);
    if (pit == _programs.end() || !pit->second.linked || count <= 0) return;
    std::vector<Vertex> verts;
    verts.reserve(static_cast<size_t>(count));
    for (int i = 0; i < count; ++i) verts.push_back(fetch_vertex(pit->second, first + i));
    draw_vertex_list(mode, verts);
}

void WebGLContext::draw_elements(uint32_t mode, int count, uint32_t type, int offset) {
    auto pit = _programs.find(_bound_program);
    auto bit = _buffers.find(_bound_elem_buf);
    if (pit == _programs.end() || !pit->second.linked || bit == _buffers.end() || count <= 0) return;
    const auto& eb = bit->second.data;
    size_t elem_sz = (type == kGlUnsignedByte) ? 1 : ((type == kGlUnsignedInt) ? 4 : 2);
    std::vector<Vertex> verts;
    verts.reserve(static_cast<size_t>(count));
    for (int i = 0; i < count; ++i) {
        size_t off = static_cast<size_t>(std::max(0, offset)) + static_cast<size_t>(i) * elem_sz;
        if (off + elem_sz > eb.size()) break;
        uint32_t idx = 0;
        if (elem_sz == 1) idx = eb[off];
        else if (elem_sz == 2) { uint16_t u16 = 0; std::memcpy(&u16, eb.data() + off, 2); idx = u16; }
        else std::memcpy(&idx, eb.data() + off, 4);
        verts.push_back(fetch_vertex(pit->second, static_cast<int>(idx)));
    }
    draw_vertex_list(mode, verts);
}

void WebGLContext::read_pixels(int x, int y, int w, int h, std::vector<uint8_t>& out_rgba) const {
    if (w <= 0 || h <= 0) { out_rgba.clear(); return; }
    out_rgba.assign(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u, 0);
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

} // namespace brwsr
