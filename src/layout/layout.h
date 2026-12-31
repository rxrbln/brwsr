// CSS Layout engine: Block, Inline, Floats, Flexbox, Grid, Tables, SVG, and Positioning
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "css/style.h"
#include "gfx/display_list.h"
#include "gfx/font.h"
#include "gfx/image.h"
#include "html/dom.h"

#include <memory>
#include <string>
#include <vector>

namespace brwsr {

struct InlineRun {
    const Node* node = nullptr;
    std::string text;
    Rect        rect;
    Color       color;
    Color       background;
    CornerRadii border_radii{};
    float       pad_x = 0.0f;
    float       pad_y = 0.0f;
    float       opacity = 1.0f;
    float       font_size = 16.0f;
    int         font_weight = 400;
    bool        font_italic = false;
    FontFamily  font_family = FontFamily::Sans;
    std::shared_ptr<const FontFamilyList> font_families;
    float       letter_spacing = 0.0f;
    bool        underline = false;
    bool        line_through = false;
    bool        visible = true;
};

struct ColumnRuleLine {
    float x = 0.0f; // horizontal center of the column rule in document coordinates
    float y = 0.0f; // top Y of this column segment
    float h = 0.0f; // height of this column segment
};

struct LayoutBox {
    const Node*   node = nullptr;
    ComputedStyle style;
    uint32_t      dom_order = 0;

    Rect border_box;
    Rect content_box;
    float pad_t = 0, pad_r = 0, pad_b = 0, pad_l = 0;
    float mar_t = 0, mar_r = 0, mar_b = 0, mar_l = 0;

    bool  is_sticky = false;
    float sticky_top = 0.0f;
    float sticky_min_y = 0.0f;
    float sticky_max_y = 0.0f;

    // Scrollable sub-container overflow content extents & clamped scroll offset
    float scroll_w = 0.0f;
    bool truncated = false; // root only: the stack was too small for all levels of the page
    float scroll_h = 0.0f;
    float scroll_left = 0.0f;
    float scroll_top = 0.0f;

    std::vector<InlineRun> inline_runs;
    std::vector<ColumnRuleLine> column_rules;
    std::vector<std::unique_ptr<LayoutBox>> children;
    std::shared_ptr<Image> image;
    std::vector<std::shared_ptr<Image>> bg_images, mask_images; // of style.bg and style.mask, null without a loaded one
    bool has_caret = false;
    Rect caret_rect;

    LayoutBox* parent = nullptr;
    float moved_x = 0.0f, moved_y = 0.0f; // by a transform that only translates; part of all positions
    float reach_r = 0.0f, reach_b = 0.0f; // right and bottom end of what this subtree adds to the page

    // Precomputed bottom-up hit-test acceleration & root O(1) Node->LayoutBox index
    Rect visual_bounds;
    bool children_need_sort = false;
    bool has_abs_children = false;
    bool inline_fragment = false; // of an inline element, on one line
    std::unique_ptr<std::vector<uint32_t>> hit_order;
    std::unique_ptr<std::pair<std::vector<float>, std::vector<float>>> grid_tracks; // used columns and rows of a grid
    std::unique_ptr<std::unordered_map<const Node*, const LayoutBox*>> box_index;

    const Node* hit_test(float px, float py, float scroll_x = 0.0f, float scroll_y = 0.0f) const;
    const LayoutBox* find_box(const Node* target) const;
    void attach_fill_images(const ImageCache& images);
    bool node_rect(const Node* target, Rect& out) const; // border box, also of inline elements
};

struct BoxMove {
    LayoutBox* box = nullptr;
    float dx = 0.0f, dy = 0.0f;
};

// Moves boxes of a finished layout with all that is in them
void move_boxes(const std::vector<BoxMove>& moves);

void clear_svg_raster_cache();

float used_line_height(const ComputedStyle& st, FontEngine& fonts); // in px
bool needs_inline_box(const ComputedStyle& st); // an inline element paints more than its text

std::unique_ptr<LayoutBox> compute_layout(const Document& doc,
                                          const StyleMap& styles,
                                          FontEngine& fonts,
                                          const ImageCache& images,
                                          float viewport_w,
                                          float viewport_h);

} // namespace brwsr
