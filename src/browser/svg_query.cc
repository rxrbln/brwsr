// The geometry of SVG elements for scripts
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"
#include "gfx/svg.h"
#include "layout/space3d.h"

namespace brwsr {

bool Browser::svg_query(Node& n, int what, float at, std::vector<float>& out) {
    const SvgAsk ask = static_cast<SvgAsk>(what);
    SvgView view;
    for (const Node* p = &n; p && p->is_element() && (p == &n || in_svg(p)); p = p->parent) if (p->tag == "svg") view.svg = p;
    const LayoutBox* box = nullptr;
    const bool alone = ask == SvgAsk::Length || ask == SvgAsk::Point;
    float sx = 0.0f, sy = 0.0f;
    if (view.svg && n.connected && !(alone && n.tag == "path")) { // a path has no lengths that depend on a layout
        flush_layout();
        const LayoutBox* layout = _layout.get();
        const StyleMap* styles = &_styles;
        sx = _scroll_x, sy = _scroll_y;
        if (n.owner_doc && n.owner_doc != _doc.get()) {
            flush_iframe_layout_if_dirty(&n);
            layout = nullptr;
            for (const auto& [id, frame] : _iframes)
                if (frame.doc_keepalive.get() == n.owner_doc) layout = frame.layout.get(), styles = &frame.styles, sx = 0.0f, sy = frame.scroll_y;
        }
        box = layout ? layout->find_box(view.svg) : nullptr;
        if (box) scrolled_by(*layout, *styles, view.svg, sx, sy);
    }
    if (!view.svg) view.svg = &n;
    if (box) {
        view.w = box->content_box.w;
        view.h = box->content_box.h;
        view.shown = true;
        view.colors = {box->style->color, box->style->svg_fill, box->style->svg_fill_current, box->style->dark, box->style->svg, box->style->zoom};
        view.vars = box->style->custom_props;
    }
    if (!svg_geometry(&n, ask, at, view, &_fonts, out)) return false;
    if (ask != SvgAsk::ScreenMatrix && ask != SvgAsk::ScreenBox) return true;
    Planar all(out.data());
    if (box) {
        const float place[6] = {1.0f, 0.0f, 0.0f, 1.0f, box->content_box.x, box->content_box.y}, scrolled[6] = {1.0f, 0.0f, 0.0f, 1.0f, -sx, -sy};
        all = Planar(scrolled) * page_mapping(*box) * Planar(place) * all;
    }
    if (ask == SvgAsk::ScreenMatrix) {
        out.assign(all.v, all.v + 6);
        return true;
    }
    const Rect r = all.bounds({out[6], out[7], out[8], out[9]});
    out = {r.x, r.y, r.w, r.h};
    return true;
}

} // namespace brwsr
