// Dependency-free SVG vector rasterizer (inline <svg> and image/svg+xml)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "core/color.h"
#include "gfx/display_list.h"
#include "gfx/font.h"
#include "gfx/image.h"
#include "gfx/path_raster.h"
#include "html/dom.h"

#include <string_view>
#include <vector>

namespace brwsr {

enum class MaskMode : uint8_t;

// Memory that the picture of one <svg> may take.
size_t svg_picture_bytes();

// Rounds a size to pixels. One that needs more memory than that is made smaller in the same ratio.
void fit_svg_picture(float& w, float& h);

// Rasterizes an inline <svg> DOM subtree into an RGBA8 Image for a box of this size. Very large ones get fewer pixels.
// An open one is as large as what it draws, see Image::svg_reach.
bool rasterize_svg_node(const Node* svg_node, int target_w, int target_h, const SvgColors& colors,
                        Image& out, FontEngine* fonts = nullptr, const std::shared_ptr<const CustomPropMap>& vars = nullptr, bool as_image = false, bool open = false);

// How far an <svg> with overflow: visible draws beyond its box
SvgReach svg_reach(const Node* svg_node, int target_w, int target_h, const SvgColors& colors, FontEngine* fonts,
                   const std::shared_ptr<const CustomPropMap>& vars);

// What scripts ask about an element in an <svg>, which they also do with one that is in no document
enum class SvgAsk : uint8_t {
    Box,          // x, y, width, height in its user units
    Matrix,       // from these to those of the nearest viewport
    ScreenMatrix, // to the content box of the outermost <svg>
    ScreenBox,    // this matrix and the box; false for what is not drawn
    Length,       // of its outline
    Point,        // x, y at a distance along it
    Text,         // for each character: UTF-16 units, advance, start, end, extent (x, y, width, height), angle
};
struct SvgView {
    const Node* svg = nullptr; // the outermost one, or the element itself
    float w = 0.0f, h = 0.0f;
    bool shown = false; // it has a box
    bool visible = true, no_pointer = false; // as its box inherits them
    SvgColors colors{};
    std::shared_ptr<const CustomPropMap> vars{};
};
bool svg_geometry(const Node* n, SvgAsk ask, float at, const SvgView& in, FontEngine* fonts, std::vector<float>& out);

// A <foreignObject> that an <svg> shows
struct SvgForeign {
    const Node* node = nullptr;
    Rect at;           // in its user units
    float to[6] = {};  // from these to the content box of the <svg>
    bool cut = false;  // by a clip, mask, filter or opacity of the <svg>, or under a shape: its picture is a part of that of the <svg>, see Node::media_image
};
// What the box of an <svg> in a page has, and not its picture
inline bool is_svg_box_property(std::string_view name) {
    return name == "opacity" || name == "display" || name == "visibility" || name == "clip-path" || name.find("mask") != std::string_view::npos;
}
std::vector<SvgForeign> svg_foreign_objects(const SvgView& in, FontEngine* fonts);

// Which elements of an <svg> take the pointer, and where (SVG 2, 15.6)
class SvgHits {
public:
    SvgHits(const SvgView& in, FontEngine* fonts);
    // The topmost one at a place in the content box. With `all`, it gets these from the top down, and the result is null.
    // `foreign` asks the same of the boxes in a <foreignObject>.
    const Node* at(float x, float y, std::vector<const Node*>* all = nullptr, const std::function<const Node*(const Node*)>& foreign = {}) const;

    // In pixels of the content box
    struct Area {
        std::vector<Subpath> edge;
        Rect bounds;
        bool even_odd = false;
    };
    struct Part {
        NodeRef node;
        std::vector<Area> areas;
        size_t clip = 0; // in `clips`, which starts with one that lets all through
        bool foreign = false; // has boxes, also where it takes nothing itself
    };
    struct Clip {
        size_t outer = 0;
        std::vector<Part> parts; // one of these has to be there
    };

private:
    bool inside(const Part& p, float x, float y) const;
    bool clipped(const Part& p, float x, float y) const;
    std::vector<Part> _parts; // in the order of painting
    std::vector<Clip> _clips;
};

// Parses and rasterizes a standalone SVG document (e.g. <img src="...svg"> or data:image/svg+xml).
bool decode_svg(std::string_view svg_xml, int target_w, int target_h, Color current_color,
                Image& out, FontEngine* fonts = nullptr);

// What a <mask> leaves of a box at the origin, as the alpha of a picture. `at` is where that is; nothing of it is outside of
// `limit`. Null draws nothing and masks all (as for an ID of no <mask>).
struct SvgMaskUse {
    const Node* mask = nullptr; // or a <clipPath>
    Rect box, limit;
    MaskMode mode{}; // match-source
    Color current = Color::black();
    std::shared_ptr<const CustomPropMap> vars;
};
// An empty image if a <clipPath> does not clip because nothing displays it.
std::shared_ptr<Image> draw_svg_mask(const SvgMaskUse& use, FontEngine* fonts, Rect& at);

// The image drawn at another size if it comes from an SVG file, else the image itself (thread-safe).
std::shared_ptr<Image> svg_at_size(const std::shared_ptr<Image>& img, float w, float h);

// Materializes a deferred below-the-fold inline <svg> Image on demand (thread-safe).
bool materialize_deferred_svg(Image& img, FontEngine& fonts);

} // namespace brwsr
