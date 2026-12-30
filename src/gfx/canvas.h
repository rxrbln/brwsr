// Native pixel-backed HTML5 Canvas 2D rendering context (RGBA8, big-endian safe)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "core/color.h"
#include "gfx/font.h"
#include "gfx/image.h"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace brwsr {

struct CanvasMat2D {
    float a = 1, b = 0, c = 0, d = 1, e = 0, f = 0;

    std::pair<float, float> apply(float x, float y) const {
        return {a * x + c * y + e, b * x + d * y + f};
    }
    CanvasMat2D mul(const CanvasMat2D& o) const {
        return {
            a * o.a + c * o.b, b * o.a + d * o.b,
            a * o.c + c * o.d, b * o.c + d * o.d,
            a * o.e + c * o.f + e, b * o.e + d * o.f + f
        };
    }
};

struct CanvasGradientSpec {
    enum class Type : uint8_t { None, Linear, Radial };
    Type type = Type::None;
    float x0 = 0, y0 = 0, r0 = 0;
    float x1 = 0, y1 = 0, r1 = 0;
    std::vector<std::pair<float, Color>> stops;

    Color sample(float x, float y) const;
};

class Canvas2D {
public:
    explicit Canvas2D(std::shared_ptr<Image> backing = nullptr, int width = 300, int height = 150);

    // Memory budget for one canvas (1 GiB RGBA8); larger ones keep their size but hold no pixels.
    static constexpr int kMaxDimension = 32767;
    static constexpr int64_t kMaxPixels = int64_t{1} << 28;

    void resize(int width, int height);
    // Size asked for by the page, also when it is over the budget.
    int width() const { return _req_w; }
    int height() const { return _req_h; }
    std::shared_ptr<Image> image() const { return _img; }

    // State stack & transforms
    void save();
    void restore();
    void translate(float tx, float ty);
    void scale(float sx, float sy);
    void rotate(float radians);
    void transform(float a, float b, float c, float d, float e, float f);
    void set_transform(float a, float b, float c, float d, float e, float f);
    void reset_transform();
    CanvasMat2D current_transform() const { return _state.xf; }

    // Style setters
    void set_fill_color(Color c) { _state.fill_color = c; _state.fill_grad.type = CanvasGradientSpec::Type::None; }
    void set_stroke_color(Color c) { _state.stroke_color = c; _state.stroke_grad.type = CanvasGradientSpec::Type::None; }
    void set_fill_gradient(const CanvasGradientSpec& g) { _state.fill_grad = g; }
    void set_stroke_gradient(const CanvasGradientSpec& g) { _state.stroke_grad = g; }
    void set_global_alpha(float a);
    void set_line_width(float w);
    void set_font(std::string_view css_font);
    void set_text_align(std::string_view align);
    void set_text_baseline(std::string_view baseline);

    // Rectangles
    void clear_rect(float x, float y, float w, float h);
    void fill_rect(float x, float y, float w, float h);
    void stroke_rect(float x, float y, float w, float h);

    // Path API
    void begin_path();
    void close_path();
    void move_to(float x, float y);
    void line_to(float x, float y);
    void quadratic_curve_to(float cpx, float cpy, float x, float y);
    void bezier_curve_to(float cp1x, float cp1y, float cp2x, float cp2y, float x, float y);
    void arc(float cx, float cy, float r, float start_ang, float end_ang, bool ccw = false);
    void ellipse(float cx, float cy, float rx, float ry, float rot, float start_ang, float end_ang, bool ccw = false);
    void rect(float x, float y, float w, float h);
    void round_rect(float x, float y, float w, float h, float radius);
    void fill(bool evenodd = false);
    void stroke();

    // Text
    float measure_text(std::string_view text, FontEngine& fonts) const;
    void fill_text(std::string_view text, float x, float y, FontEngine& fonts);

    // Pixel & Image blitting
    void draw_image(const Image& src, float sx, float sy, float sw, float sh,
                    float dx, float dy, float dw, float dh);
    void get_image_data(int x, int y, int w, int h, std::vector<uint8_t>& out_rgba) const;
    void put_image_data(const uint8_t* rgba, int w, int h, int dx, int dy);

    // Export
    std::string to_data_url_png() const;

private:
    struct Subpath {
        std::vector<std::pair<float, float>> pts;
        bool closed = false;
    };
    struct State {
        CanvasMat2D xf;
        Color fill_color = Color::black();
        Color stroke_color = Color::black();
        CanvasGradientSpec fill_grad;
        CanvasGradientSpec stroke_grad;
        float global_alpha = 1.0f;
        float line_width = 1.0f;
        float font_size = 10.0f;
        int   font_weight = 400;
        bool  font_italic = false;
        FontFamily font_family = FontFamily::Sans;
        std::string text_align = "start";
        std::string text_baseline = "alphabetic";
    };

    void mark_mutated();
    void blend_px(int x, int y, Color c, uint8_t cov);
    void fill_polys(const std::vector<Subpath>& polys, Color solid, const CanvasGradientSpec& grad, bool evenodd);
    void stroke_polys(const std::vector<Subpath>& polys, Color solid, const CanvasGradientSpec& grad);

    std::shared_ptr<Image> _img;
    int _req_w = 0;
    int _req_h = 0;
    State _state;
    std::vector<State> _stack;
    std::vector<Subpath> _path;
};

} // namespace brwsr
