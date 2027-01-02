// Native pixel-backed HTML5 Canvas 2D rendering context (RGBA8, big-endian safe)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "core/color.h"
#include "css/filter_ops.h"
#include "gfx/font.h"
#include "gfx/gradient_ramp.h"
#include "gfx/image.h"
#include "gfx/path_raster.h"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace brwsr {

// Gradient or pattern of a fill or stroke style, in the coordinates of the page's drawing.
struct CanvasShader {
    enum class Type : uint8_t { Linear, Radial, Conic, Pattern };
    Type type = Type::Linear;
    float x0 = 0, y0 = 0, r0 = 0; // conic gradients keep their start angle in r0
    float x1 = 0, y1 = 0, r1 = 0;
    std::vector<GradientRamp::Stop> stops; // ordered by position
    std::shared_ptr<const Image> image;
    bool repeat_x = true, repeat_y = true;
    Affine pattern_xf;
};

// Names as in globalCompositeOperation; the blend modes follow the order of BlendMode.
enum class CanvasComposite : uint8_t {
    SourceOver, SourceIn, SourceOut, SourceAtop,
    DestinationOver, DestinationIn, DestinationOut, DestinationAtop,
    Lighter, Copy, Xor,
    Multiply, Screen, Overlay, Darken, Lighten, ColorDodge, ColorBurn, HardLight,
    SoftLight, Difference, Exclusion, Hue, Saturation, Color, Luminosity,
};

struct CanvasTextMetrics {
    float width = 0;
    float left = 0, right = 0, ascent = 0, descent = 0; // ink box relative to the alignment point
    float font_ascent = 0, font_descent = 0;
    float em_ascent = 0, em_descent = 0;
    float alphabetic = 0, hanging = 0, ideographic = 0; // these baselines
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
    Affine current_transform() const { return _state.xf; }
    // Applied to path points before the current transform, for Path2D::addPath(path, transform).
    void push_path_transform(const Affine& m) { _path_xf.push_back(_path_xf.empty() ? m : _path_xf.back().mul(m)); }
    void pop_path_transform() { if (!_path_xf.empty()) _path_xf.pop_back(); }

    // Style setters
    void set_fill_color(Color c) { _state.fill = {c, nullptr}; }
    void set_stroke_color(Color c) { _state.stroke = {c, nullptr}; }
    void set_fill_shader(std::shared_ptr<const CanvasShader> s) { _state.fill.shader = std::move(s); }
    void set_stroke_shader(std::shared_ptr<const CanvasShader> s) { _state.stroke.shader = std::move(s); }
    void set_global_alpha(float a);
    void set_line_width(float w);
    void set_line_cap(LineCap c) { _state.line.cap = c; }
    void set_line_join(LineJoin j) { _state.line.join = j; }
    void set_miter_limit(float v);
    void set_line_dash(std::vector<float> dash) { _state.line.dash = std::move(dash); }
    void set_line_dash_offset(float v);
    // Returns false for an unknown name, which leaves the operation unchanged.
    bool set_composite(std::string_view name);
    void set_shadow_color(Color c) { _state.shadow_color = c; }
    void set_shadow_blur(float v);
    void set_shadow_offset(float x, float y);
    void set_smoothing(bool on) { _state.smoothing = on; }
    struct FontText { std::string font, stretch, caps; }; // as they are read back
    // False for what is no font, which leaves the old one. `scope`: font_scope() of the document whose @font-face rules count,
    // `of`: what relative sizes and weights refer to
    bool set_font(std::string_view css_font, uint64_t scope = 0, const ComputedStyle* of = nullptr, float root_px = 16.0f, FontText* text = nullptr);
    bool set_font_caps(std::string_view word);
    void set_font(FontFamily family, std::shared_ptr<const FontFamilyList> families, float size, int weight, bool italic) {
        _state.font_family = family, _state.font_families = std::move(families), _state.font_size = size, _state.font_weight = weight, _state.font_italic = italic;
    }
    // Size of the page for units like vw in the next two
    void set_viewport(float w, float h) { _vw = w, _vh = h; }
    // A list of CSS filter functions; false for an invalid one, which leaves the old list
    bool set_filter(std::string_view css);
    // A length with its unit, and as it is read back; em follows the font
    bool set_letter_spacing(std::string_view css, std::string& text) { return set_spacing(_state.letter_css, css, text); }
    bool set_word_spacing(std::string_view css, std::string& text) { return set_spacing(_state.word_css, css, text); }
    void set_kerning(bool on) { _state.kerning = on, update_font(); }
    bool set_font_stretch(std::string_view word);
    void set_direction(bool right) { _state.flow = {right ? TextDirection::FromRight : TextDirection::FromLeft}, _state.start_right = right; }
    void set_text_align(std::string_view align);
    void set_run(const TextSpacing& spacing, TextFlow flow) { _state.spacing = spacing, _state.flow = flow; }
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
    void arc_to(float x1, float y1, float x2, float y2, float r);
    void svg_path(std::string_view d);
    void fill(bool evenodd = false);
    void stroke();
    void clip(bool evenodd = false);
    bool is_point_in_path(float x, float y, bool evenodd = false) const;
    bool is_point_in_stroke(float x, float y) const;
    // Sets the current path aside while a Path2D is drawn.
    void push_path();
    void pop_path();

    // Text
    CanvasTextMetrics measure_text(std::string_view text, FontEngine& fonts) const;
    // `max_width` > 0 squeezes longer text to that width.
    void fill_text(std::string_view text, float x, float y, FontEngine& fonts, float max_width = 0.0f);
    void stroke_text(std::string_view text, float x, float y, FontEngine& fonts, float max_width = 0.0f);

    // Pixel & Image blitting
    void draw_image(const Image& src, float sx, float sy, float sw, float sh,
                    float dx, float dy, float dw, float dh);
    void get_image_data(int x, int y, int w, int h, std::vector<uint8_t>& out_rgba) const;
    void put_image_data(const uint8_t* rgba, int w, int h, int dx, int dy);

    // Export
    std::string to_data_url_png() const;

private:
    struct Style {
        Color color = Color::black();
        std::shared_ptr<const CanvasShader> shader; // replaces the colour if set
    };
    // Part of the canvas that clip() leaves; without coverage bytes the whole box counts.
    struct ClipMask {
        PixelRect box;
        std::vector<uint8_t> cov;
        const uint8_t* row(int y) const {
            return cov.empty() ? nullptr : cov.data() + static_cast<size_t>(y - box.y0) * static_cast<size_t>(box.x1 - box.x0);
        }
    };
    struct PaintSource;
    // Draws the coverage of a shape inside the given rectangle.
    using Shape = std::function<void(const PixelRect&, const CoverageRow&)>;
    struct State {
        Affine xf;
        Style fill, stroke;
        std::shared_ptr<const ClipMask> clip;
        float global_alpha = 1.0f;
        StrokeStyle line;
        CanvasComposite composite = CanvasComposite::SourceOver;
        Color shadow_color = Color::clear();
        float shadow_blur = 0.0f, shadow_x = 0.0f, shadow_y = 0.0f;
        bool  smoothing = true;
        float font_size = 10.0f;
        int   font_weight = 400;
        bool  font_italic = false;
        FontFamily font_family = FontFamily::Sans;
        std::shared_ptr<const FontFamilyList> font_families;
        std::string text_align = "start";
        std::string text_baseline = "alphabetic";
        TextSpacing spacing;
        TextFlow flow{TextDirection::FromLeft};
        bool  start_right = false; // textAlign "start" is the right end
        bool  kerning = true;
        float stretch = 100.0f;
        FontCaps caps = FontCaps::Normal;
        std::shared_ptr<const FontFamilyList> named; // `font_families` before spacing, kerning, stretch and capitals
        std::string letter_css, word_css, filter_css; // empty for the defaults
        std::shared_ptr<const FilterList> filter;
    };

    bool set_spacing(std::string& to, std::string_view css, std::string& text);
    void update_font();
    void mark_mutated();
    void make_writable();
    PixelRect clip_box() const;
    Affine path_transform() const { return _path_xf.empty() ? _state.xf : _state.xf.mul(_path_xf.back()); }
    std::pair<float, float> last_point() const; // in pixels
    void curve_start(float x, float y);
    void paint(const Shape& shape, const PixelRect& bounds, const PaintSource& src);
    void paint_plain(const Shape& shape, const PixelRect& bounds, const PaintSource& src);
    void composite(const Shape& shape, const PixelRect& area, const PaintSource& src, uint32_t alpha, CanvasComposite op);
    void fill_polys(const std::vector<Subpath>& polys, const Style& style, bool evenodd);
    std::vector<Subpath> outline(const std::vector<Subpath>& polys) const;
    struct TextRun;
    TextRun layout(std::string_view text, FontEngine& fonts) const;
    std::vector<Subpath> text_paths(const TextRun& run, float x, float y, float squeeze, FontEngine& fonts);
    void draw_emoji(const TextRun& run, float x, float y, float squeeze, FontEngine& fonts);
    void draw_text(std::string_view text, float x, float y, FontEngine& fonts, float max_width, bool stroked);

    std::shared_ptr<Image> _img;
    int _req_w = 0;
    int _req_h = 0;
    float _vw = 0.0f, _vh = 0.0f;
    State _state;
    std::vector<State> _stack;
    size_t _unsaved = 0; // save() calls beyond the limit of the stack
    std::vector<Subpath> _path; // in pixels
    struct SavedPath {
        std::vector<Subpath> path;
        std::vector<Affine>  xf;
    };
    std::vector<SavedPath> _saved_paths;
    std::vector<Affine> _path_xf;
    std::unordered_map<uint64_t, std::shared_ptr<const std::vector<Subpath>>> _glyph_paths;
};

} // namespace brwsr
