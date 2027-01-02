// The geometry of SVG elements for scripts
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"
#include "gfx/svg.h"
#include "layout/space3d.h"

namespace brwsr {

namespace {

SvgView view_of(const LayoutBox& box) {
    const ComputedStyle& st = *box.style;
    return {box.node, box.content_box.w, box.content_box.h, true, st.visible, st.pointer_events_none,
            {st.color, st.svg_fill, st.svg_fill_current, st.dark, st.svg, st.zoom}, st.custom_props};
}

} // namespace

const Node* Page::hit_svg(const LayoutBox& box, float x, float y, std::vector<const Node*>* all, const std::function<const Node*(const Node*)>& foreign) {
    const Document* const doc = box.node->owner_doc;
    if (!doc) return nullptr;
    const SvgView now = view_of(box);
    KeptSvgHits& kept = _svg_hits[box.node->id];
    const SvgView& then = kept.view;
    const bool same = kept.hits && kept.node == box.node && kept.svg_gen == doc->_svg_gen && kept.names_gen == doc->_names_gen && kept.fonts_gen == _fonts.web_font_generation() &&
                      then.w == now.w && then.h == now.h && then.visible == now.visible && then.no_pointer == now.no_pointer && then.vars == now.vars &&
                      then.colors.zoom == now.colors.zoom && then.colors.fill.transparent() == now.colors.fill.transparent() && then.colors.fill_is_current == now.colors.fill_is_current;
    if (!same) {
        kept = {box.node, doc->_svg_gen, doc->_names_gen, _fonts.web_font_generation(), now, std::make_unique<SvgHits>(now, &_fonts)};
        for (auto it = _svg_hits.begin(); it != _svg_hits.end();) { // the others that are of no use any more
            const Node* n = it->second.node;
            if (n && n->connected && n->owner_doc && n->owner_doc->_svg_gen == it->second.svg_gen) ++it;
            else it = _svg_hits.erase(it);
        }
        const auto it = _svg_hits.find(box.node->id);
        return it != _svg_hits.end() ? it->second.hits->at(x, y, all, foreign) : nullptr;
    }
    return kept.hits->at(x, y, all, foreign);
}

bool Page::svg_query(Node& n, int what, float at, std::vector<float>& out) {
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
        view = view_of(*box);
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
