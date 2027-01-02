// CSS Layout engine: Block, Inline, Floats, Flexbox, Grid, Tables, SVG, and Positioning
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "css/style.h"
#include "gfx/clip_shape.h"
#include "gfx/display_list.h"
#include "gfx/font.h"
#include "gfx/image.h"
#include "html/dom.h"

#include <array>
#include <cmath>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace brwsr {

struct InlineRun {
    const Node* node = nullptr;
    std::string text;
    Rect        rect;            // as high as the line height
    float       from_x = 0.0f, from_y = 0.0f; // before LayoutBox::shift
    float       text_h = 0.0f;   // of the font, in the middle of it; 0 = all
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
    TextFlow    flow;            // `text` is in the order in which it is read
    float       letter_spacing = 0.0f, word_spacing = 0.0f;
    TextSpacing spacing() const { return {letter_spacing, word_spacing}; }
    float       hang = 0.0f;     // width of the spaces at the end of a line that do not count
    TextLines   lines;
    std::shared_ptr<const TextInk> ink; // with the colors that are not `color`
    bool        visible = true;
    bool        slotted = false; // `node` is a host, the text is in the slot without a name of it

    Rect text_rect() const { return text_h > 0.0f ? Rect{rect.x, rect.y + std::floor((rect.h - text_h) * 0.5f), rect.w, text_h} : rect; }
};

struct ColumnRuleLine {
    float x = 0.0f; // horizontal center of the column rule in document coordinates
    float y = 0.0f; // top Y of this column segment
    float h = 0.0f; // height of this column segment
};

// Margins that meet and count as one (CSS 2.1 8.3.1)
struct MarginSet {
    float pos = 0.0f, neg = 0.0f;
    void add(float m) { (m > 0.0f ? pos : neg) = m > 0.0f ? std::max(pos, m) : std::min(neg, m); }
    void add(const MarginSet& o) { pos = std::max(pos, o.pos); neg = std::min(neg, o.neg); }
    float sum() const { return pos + neg; }
};

struct LineSpan {
    float top = 0.0f, bottom = 0.0f;
};

// Of a part of a divided box, on a line or in a column: where it is in the box that the parts make together
struct BoxSlice {
    float before = 0.0f, total = 0.0f;
    float border_start = 0.0f, border_end = 0.0f, pad_start = 0.0f, pad_end = 0.0f; // of the whole one
    bool vertical = false;
};

struct LayoutBox;

struct BoxIndex : std::unordered_map<const Node*, const LayoutBox*> {
    std::unordered_map<const Node*, std::array<const LayoutBox*, 2>> generated; // ::before and ::after
};

struct LayoutBox {
    LayoutBox() = default;
    ~LayoutBox(); // without recursion
    LayoutBox(LayoutBox&&) = default;
    LayoutBox& operator=(LayoutBox&&) = default;

    const Node*   node = nullptr;
    StyleRef style;
    uint32_t      dom_order = 0;
    enum Generated : uint8_t { NotGenerated, Before, After, OtherPseudo };
    Generated     generated = NotGenerated; // of a pseudo-element of `node`

    Rect border_box;
    Rect content_box;
    // Of a box that was kept and moved: where its layout had put it, and the sum of all moves since. Each place is made from these,
    // as the roundings of float would add up otherwise
    struct Shift { float border_x = 0.0f, border_y = 0.0f, content_x = 0.0f, content_y = 0.0f; double dx = 0.0, dy = 0.0; bool on = false; } shift;
    float pad_t = 0, pad_r = 0, pad_b = 0, pad_l = 0;
    float mar_t = 0, mar_r = 0, mar_b = 0, mar_l = 0;
    float auto_x = 0.0f, auto_y = 0.0f; // what each automatic margin of an item of a flex box takes, 0 in those above
    MarginSet top_mar, bot_mar; // with those of the children that meet them
    bool  collapses = false; // nothing is between the two
    float flow_h = 0.0f;     // height of the content, whatever the height of the box
    float frame_top = 0.0f, frame_gap_x = 0.0f, frame_gap_w = 0.0f; // <fieldset>: the frame begins below the top and has a gap for the legend

    uint32_t top_layer = 0;  // place in the top layer; a child of the root box
    bool  is_sticky = false; // it moves with the scrolling of the page, not of a box in it
    StickyRange sticky;

    // Scrollable sub-container overflow content extents & clamped scroll offset
    float scroll_w = 0.0f;
    bool truncated = false; // root only: the stack was too small for all levels of the page
    uint32_t laid_out = 0;  // root only: how often the layout of an element was computed
    // What the layout of a block was made from, for the next one: see LayoutCtx::kept_block()
    struct Origin { float x = 0.0f, y = 0.0f, w = 0.0f, h = 0.0f; Rect box; int ordinal = 0; } origin;
    bool robbed = false; // a box in it went into the next layout
    bool closed = false; // all that it depends on is in `origin` and its own nodes, and nothing around it depends on more than its size
    bool plain = false;  // nothing in it is moved or sized after the layout
    bool open_items = false; // it contains items of a list that is around it
    // Of an item of a flex box or grid and a cell of a table, also for the next layout: see LayoutCtx::layout_item()
    struct Item {
        struct Width { uint8_t kind; float room, width; };
        std::vector<Width> widths; // as measured for this much room
        struct Made {
            float w = 0.0f, h = 0.0f;
            bool shrink = false;
            float forced_w = -1.0f, forced_h = -1.0f;
            bool later = false; // it gets its height in the next step
            bool by_content = false; // forced_h comes from the content, so percentages of it are auto
            bool operator==(const Made&) const = default;
        } made;
        bool closed = false; // the box depends on nothing else
        bool kept = false;   // it is from the last layout
        bool settled = false;
        float h = 0.0f, content_h = 0.0f, baseline = NAN; // before it was fitted into its place
        float fitted = 0.0f; // by how much it was made higher, or its content was moved down
    };
    std::unique_ptr<Item> item;
    float scroll_h = 0.0f;
    float scroll_left = 0.0f;
    float scroll_top = 0.0f;
    float rel_x = 0.0f, rel_y = 0.0f; // how far position: relative has moved it

    std::vector<InlineRun> inline_runs;
    std::vector<ColumnRuleLine> column_rules;
    std::vector<std::unique_ptr<LayoutBox>> children;
    std::shared_ptr<Image> image;
    std::vector<std::shared_ptr<Image>> bg_images, mask_images; // of style.bg and style.mask, null without a loaded one
    std::shared_ptr<Image> border_image; // of style.border_image, null without a loaded one
    struct Baselines { // of the first and the last line of text, from content_box.y
        float first = 0.0f, last = 0.0f;
        bool any = false;
        void add(float y) {
            first = any ? std::min(first, y) : y;
            last = any ? std::max(last, y) : y;
            any = true;
        }
        void move(float dy) { first += dy, last += dy; } // with the text, in a box that stays
    } baselines;
    size_t baseline_child = SIZE_MAX; // the item of a flex box or grid whose baseline is that of the box
    std::vector<Rect> mask_areas; // places of those from a <mask>, from the corner of border_box
    struct ClipMask { // what a <clipPath> leaves: null for nothing. The place is from the corner of border_box
        std::shared_ptr<Image> image;
        Rect at;
        bool operator==(const ClipMask&) const = default;
    };
    std::vector<std::shared_ptr<const SvgFilterRef>> svg_filters; // of each url() in filter and backdrop-filter, null for none
    std::unique_ptr<ClipMask> clip_mask; // null if clip-path has no reference or that to none
    struct FieldMarks {
        Rect caret; // without a width if it is not shown
        std::vector<Rect> selected;
    };
    std::unique_ptr<FieldMarks> marks; // of a text field

    std::unique_ptr<BoxSlice> slice; // null for a box in one piece
    LayoutBox* next_part = nullptr; // of a box that is divided between columns
    std::vector<LineSpan> line_spans; // while its columns are made
    bool spans_columns = false;

    LayoutBox* parent = nullptr;
    float moved_x = 0.0f, moved_y = 0.0f; // by a transform that only translates; part of all positions
    float reach_r = 0.0f, reach_b = 0.0f; // right and bottom end of what this subtree adds to the page

    // Precomputed bottom-up hit-test acceleration & root O(1) Node->LayoutBox index
    Rect visual_bounds;
    bool children_need_sort = false;
    bool has_abs_children = false;
    uint8_t text_trim = 0;        // text-box-trim, also of a box around it whose first or last line is here
    bool inline_fragment = false; // of an inline element, on one line
    bool block_part = false;      // one around blocks that divide the element
    bool in_picture = false;      // a <foreignObject> that the picture of its <svg> shows
    bool lasting = false;         // of an inline element, also if its style draws nothing but text
    std::unique_ptr<std::vector<uint32_t>> hit_order;
    // Of many children in the order of painting: around 16 in the first level, around 16 of those in the next
    struct HitArea { float l, t, r, b; };
    mutable std::unique_ptr<std::vector<std::vector<HitArea>>> hit_areas; // made by the first hit test
    struct GridTracks { std::vector<float> cols, rows, col_at, row_at; }; // sizes, and distances from the start of the content box
    std::unique_ptr<GridTracks> grid_tracks; // the used ones of a grid
    std::vector<const LayoutBox*> top_layer_boxes() const; // of a root box, from the lowest
    std::unique_ptr<BoxIndex> box_index;

    // What is hit inside of the <svg> of a box, at a place in its content box
    using InsideSvg = std::function<const Node*(const LayoutBox& box, float x, float y, std::vector<const Node*>* all, const std::function<const Node*(const Node*)>& foreign)>;
    // The element drawn on top; with `all` every one there from the top to the bottom, and no result
    const Node* hit_test(float px, float py, float scroll_x = 0.0f, float scroll_y = 0.0f, std::vector<const Node*>* all = nullptr, const InsideSvg* svg = nullptr) const;
    const LayoutBox* find_box(const Node* target) const;
    const LayoutBox* find_generated(const Node* owner, bool after) const; // of the root box
    Rect picture_rect() const; // the content box, and how far an open <svg> draws beyond it
    void attach_fill_images(const ImageCache& images);
    // Where the content is, also outside of the box
    Rect content_extent() const;
    Rect scrolled_extent() const; // the same for a scroller, with the margins in its flow and its padding
    Rect padding_box() const;
    ClipOutline clip_outline() const; // of its clip-path
    Rect clip_edge() const; // of overflow: clip with its margin, otherwise the padding box
    Rect containing_block(float vw, float vh) const; // in a view of this size; for position: sticky the scroller
    // The positions that a box with scroll_w and scroll_h can scroll to; below 0 where the content begins at the other end
    Rect scroll_range() const;
    Rect resize_grip(bool& x, bool& y) const; // in the corner, empty if the user cannot change the size; the axes that change
    bool scrolls_back_x() const;
    bool scrolls_back_y() const;
    bool node_rect(const Node* target, Rect& out, std::vector<Rect>* lines = nullptr, bool whole = false) const; // border box, also of inline elements; `lines`: one for each line; `whole`: with those without a size
    bool screen_rect(const Node* target, Rect& out, std::vector<Rect>* lines = nullptr) const; // the same, after the transforms
    void to_screen(const Node* target, Rect& all, std::vector<Rect>* rects = nullptr) const; // applies them to parts of the element
};

struct BoxMove {
    LayoutBox* box = nullptr;
    float dx = 0.0f, dy = 0.0f;
    bool placed = false; // to where the insets in its style say, not by a transform
};

// Whether the new insets of an absolutely positioned box only move it, and nothing else in the page
bool moves_by_insets(const LayoutBox& box, const ComputedStyle& to);

// The parts from the first to the last one, whose borders are cut already
void join_parts(const std::vector<LayoutBox*>& parts, bool vertical);
// The corners at the top, right, bottom and left edge become square
void cut_corners(ComputedStyle& st, bool top, bool right, bool bottom, bool left);
// During the layout: with all that is in it
void move_tree(LayoutBox& box, float dx, float dy);

// Moves boxes of a finished layout with all that is in them
void move_boxes(const std::vector<BoxMove>& moves);

void clear_svg_raster_cache();

// Draws the picture of the box of an <svg>: now, now and not to be kept, or when it gets visible
enum class SvgDrawing : uint8_t { Now, Once, Later };
void draw_svg_box(LayoutBox& b, FontEngine& fonts, SvgDrawing how);

// Gives the elements in <svg>s the pictures of their masks; true if something changed
bool attach_svg_masks(const Document& doc, const ImageCache& images);
const Node* outer_svg(const Node* n); // the outermost one around it, or itself
// Which <svg> show parts of another one, and those with a <mask> of a box
struct SvgUsers {
    std::unordered_map<const Node*, std::unordered_set<const Node*>> by_svg;
    std::unordered_set<const Node*> masks;
};
SvgUsers svg_users(const LayoutBox& root, const FontEngine& fonts);

float used_line_height(const ComputedStyle& st, FontEngine& fonts); // in px
float tab_width(const ComputedStyle& st, float space, float from); // of a tab that begins `from` the edge of the block
std::string apply_text_transform(std::string s, TextTransform tt);
float measure_run(std::string_view text, const InlineRun& run, FontEngine& fonts); // width of text in the style of the run
float normal_line_height(const ComputedStyle& st, FontEngine& fonts);
float normal_line_height(const FontMetrics& m);
bool needs_inline_box(const ComputedStyle& st); // an inline element paints more than its text
bool contains_fixed(const Node* n, const ComputedStyle& st); // the boxes with position: fixed inside belong to it
void undecorated(ComputedStyle& s); // for the parts of an inline element around blocks: what only its lines show

// Notes the sizes of the query containers for the styles; marks what is in those that changed and returns true if some did.
// `fresh` tells if one of them had no size before
bool update_containers(Document& doc, const LayoutBox& root, bool& fresh);

// The first place where the layouts differ, positions by more than 0.01px and the steps of a float there; empty if none
std::string layout_difference(const LayoutBox& a, const LayoutBox& b);

// `last`: the previous layout in a view of the same size, with the same fonts and images. What did not change since then is
// taken out of it: Document::layout_changed(). With `afresh` no box is used twice, for the comparison
std::unique_ptr<LayoutBox> compute_layout(const Document& doc,
                                          const StyleMap& styles,
                                          FontEngine& fonts,
                                          const ImageCache& images,
                                          float viewport_w,
                                          float viewport_h,
                                          LayoutBox* last = nullptr, bool afresh = false);

} // namespace brwsr
