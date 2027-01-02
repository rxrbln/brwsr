// CSS View Transitions 1: pictures of the old state, the tree of pseudo-elements and its styles. js/view_transition.js.h has the
// steps and the promises; the tree hangs on Document::transition
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

#include "gfx/moving_layers.h"
#include "gfx/paint.h"
#include "layout/space3d.h"

namespace brwsr {

namespace {

std::string px(float v) {
    char text[48];
    std::snprintf(text, sizeof text, "%.9gpx", static_cast<double>(v));
    return text;
}

// From the corner of the snapshot containing block to where the element is seen, for a box of w x h that is transformed around its center
std::string transform_text(const Planar& seen, float w, float h) {
    const float there[6] = {1.0f, 0.0f, 0.0f, 1.0f, w * 0.5f, h * 0.5f}, back[6] = {1.0f, 0.0f, 0.0f, 1.0f, -w * 0.5f, -h * 0.5f};
    const Planar m = Planar(back) * seen * Planar(there);
    char text[320];
    const auto v = [&](int i) { return static_cast<double>(m.v[i]); };
    if (m.affine()) std::snprintf(text, sizeof text, "matrix(%.9g,%.9g,%.9g,%.9g,%.9g,%.9g)", v(0), v(1), v(2), v(3), v(4), v(5));
    else std::snprintf(text, sizeof text, "matrix3d(%.9g,%.9g,0,%.9g,%.9g,%.9g,0,%.9g,0,0,1,0,%.9g,%.9g,0,%.9g)", v(0), v(1), v(6), v(2), v(3), v(7), v(4), v(5), v(8));
    return text;
}

Node* add_part(Document& doc, Node& parent, const char* tag, const CapturedElement& of) {
    std::unique_ptr<Node> n = doc.create_element(tag);
    n->set_attr("name", of.name);
    if (!of.classes.empty()) n->set_attr("class", of.classes);
    return parent.append_child(std::move(n));
}

} // namespace

// The layout, the scroll position and the size of the window of a document
Page::TransitionView Page::transition_view(Document& doc) {
    TransitionView v;
    IframeState* frame = nullptr;
    Node* const root = doc.document_element();
    v.layout = root ? flushed_layout(*root, &frame) : nullptr;
    if (&doc == _doc.get()) v.area = {_scroll_x, _scroll_y, _layout_w, _layout_h};
    else if (frame) v.area = {0.0f, frame->scroll_y, static_cast<float>(frame->width), static_cast<float>(frame->height)};
    v.styles = frame ? &frame->styles : &_styles;
    return v;
}

// False if the element has no single box
bool Page::place_in_transition(const TransitionView& v, const Node& n, CapturedElement& out) {
    const LayoutBox* const box = v.layout ? v.layout->find_box(&n) : nullptr;
    if (!box) return false;
    const Node* const root = n.owner_doc->document_element();
    const ComputedStyle* const at_root = style_of(*root);
    const float unit = at_root ? 1.0f / at_root->zoom : 1.0f; // the tree inherits the zoom
    Planar seen;
    out.w = v.area.w;
    out.h = v.area.h;
    if (&n != root) {
        float sx = v.area.x, sy = v.area.y;
        scrolled_by(*v.layout, *v.styles, &n, sx, sy);
        const float corner[6] = {1.0f, 0.0f, 0.0f, 1.0f, box->border_box.x, box->border_box.y}, scrolled[6] = {1.0f, 0.0f, 0.0f, 1.0f, -sx, -sy};
        seen = Planar(scrolled) * page_mapping(*box) * Planar(corner);
        out.w = box->border_box.w;
        out.h = box->border_box.h;
        if (!seen.finite()) seen = {};
    }
    for (const int i : {4, 5}) seen.v[i] *= unit;
    for (const int i : {6, 7}) seen.v[i] /= unit;
    out.place = "width:" + px(out.w * unit) + ";height:" + px(out.h * unit) + ";transform:" + transform_text(seen, out.w * unit, out.h * unit);
    out.look.clear();
    std::string value;
    for (const char* name : {"writing-mode", "direction", "text-orientation", "mix-blend-mode", "backdrop-filter", "color-scheme"}) {
        if (!_computed_text(const_cast<Node*>(&n), name, {}, value)) continue;
        if (std::string_view(name) == "backdrop-filter") out.backdrop = value;
        out.look += std::string(";") + name + ":" + value;
    }
    return true;
}

// "For each element of every element that is connected, in paint order": the names and what has them. False if one is there twice
bool Page::named_in_transition(const TransitionView& v, Document& doc, std::vector<std::pair<std::string, Node*>>& out) {
    std::vector<const Node*> nodes;
    std::unordered_set<const Node*> seen;
    const auto is_named = [&](const Node* n) {
        const ComputedStyle* const st = style_of(*n);
        return st && st->transition_name && !st->transition_name->name.empty();
    };
    Node* const root = doc.document_element();
    const auto add = [&](const Node* n) { if (is_named(n) && seen.insert(n).second) nodes.push_back(n); };
    add(root);
    for (const Node* n : named_in_paint_order(*v.layout)) add(n);
    walk_nodes(doc.root.get(), true, [&](Node* n) { // what the painter left out, as it cannot be seen
        if (n->is_element()) add(n);
        return true;
    });
    std::unordered_set<std::string> names;
    for (const Node* n : nodes) {
        if (!v.layout->find_box(n)) continue;
        std::string name = style_of(*n)->transition_name->name;
        if (name == TransitionName::kMatchElement) name = std::string(TransitionName::kMadeUp) + std::to_string(static_cast<uint32_t>(n->id));
        if (!names.insert(name).second) {
            log_console("[view transition] Unexpected duplicate view-transition-name: " + name);
            return false;
        }
        out.emplace_back(std::move(name), const_cast<Node*>(n));
    }
    return true;
}

// 7.3.1 "capture the old state"
bool Page::capture_old_state(Document& doc) {
    const TransitionView v = transition_view(doc);
    std::vector<std::pair<std::string, Node*>> named;
    if (!v.layout || v.area.w < 1.0f || v.area.h < 1.0f || !named_in_transition(v, doc, named)) return false;
    auto state = std::make_unique<TransitionState>();
    state->w = v.area.w;
    state->h = v.area.h;
    for (const auto& [name, n] : named) n->in_transition = true;
    for (const auto& [name, n] : named) {
        CapturedElement c;
        c.name = name;
        if (!place_in_transition(v, *n, c)) continue;
        for (const std::string& k : style_of(*n)->transition_name->classes) c.classes += (c.classes.empty() ? "" : " ") + k;
        Rect place;
        c.old = std::make_unique<TransitionPicture>();
        c.old->image = draw_element_picture(*v.layout->find_box(n), v.area, _dpr * _zoom, _fonts, place);
        c.old->x = place.x, c.old->y = place.y, c.old->w = place.w, c.old->h = place.h;
        c.old->width = c.w, c.old->height = c.h;
        c.old_place = c.place;
        c.old_backdrop = c.backdrop;
        state->named.push_back(std::move(c));
    }
    for (const auto& [name, n] : named) n->in_transition = false;
    state->holds = true;
    if (&doc == _doc.get()) hold_picture(*state);
    doc.transition = std::move(state);
    return true;
}

// 7.3 "activate view transition"
Page::TransitionAnswer Page::activate_transition(Document& doc) {
    TransitionState& t = *doc.transition;
    release_picture(doc);
    const TransitionView v = transition_view(doc);
    std::vector<std::pair<std::string, Node*>> named;
    if (!v.layout || v.area.w != t.w || v.area.h != t.h || !named_in_transition(v, doc, named)) return TransitionAnswer::Failed;
    for (const auto& [name, n] : named) {
        auto it = std::find_if(t.named.begin(), t.named.end(), [&](const CapturedElement& c) { return c.name == name; });
        if (it == t.named.end()) {
            it = t.named.emplace(t.named.end());
            it->name = name;
        }
        it->now = NodeRef(n);
        it->classes.clear();
        for (const std::string& k : style_of(*n)->transition_name->classes) it->classes += (it->classes.empty() ? "" : " ") + k;
    }
    for (const auto& [name, n] : named) n->in_transition = true;

    t.holder = doc.create_element("::holder");
    Node* const tree = t.holder->append_child(doc.create_element("::view-transition"));
    for (const CapturedElement& c : t.named) {
        Node* const pair = add_part(doc, *add_part(doc, *tree, "::view-transition-group", c), "::view-transition-image-pair", c);
        if (c.old) t.pictures.emplace(add_part(doc, *pair, "::view-transition-old", c), *c.old);
        if (c.now) t.pictures[add_part(doc, *pair, "::view-transition-new", c)].element = static_cast<uint32_t>(c.now->id);
    }
    tree->parent = doc.document_element();
    tree->set_connected_recursive(true);
    return follow_transition(doc, v) ? TransitionAnswer::Goes : TransitionAnswer::Failed;
}

// 7.9 "update pseudo-element styles"
bool Page::follow_transition(Document& doc, const TransitionView& v) {
    TransitionState& t = *doc.transition;
    std::string css;
    for (CapturedElement& c : t.named) {
        const std::string id = serialize_identifier(c.name), of = "(" + id + "){";
        Node* const now = c.now.get();
        if (now ? !now->connected || !place_in_transition(v, *now, c) : !c.old) return false; // what left keeps its last place
        css += ":root::view-transition-group" + of + c.place + c.look + "}";
        if (c.old && now) {
            css += "@keyframes -ua-view-transition-group-anim-" + id + "{from{" + c.old_place + ";backdrop-filter:" + (c.old_backdrop.empty() ? "none" : c.old_backdrop) + "}}";
            css += ":root::view-transition-group" + of + "animation-name:-ua-view-transition-group-anim-" + id + "}";
            css += ":root::view-transition-image-pair" + of + "isolation:isolate}";
            css += ":root::view-transition-old" + of + "animation-name:-ua-view-transition-fade-out,-ua-mix-blend-mode-plus-lighter}";
            css += ":root::view-transition-new" + of + "animation-name:-ua-view-transition-fade-in,-ua-mix-blend-mode-plus-lighter}";
        } else css += now ? ":root::view-transition-new" + of + "animation-name:-ua-view-transition-fade-in}" : ":root::view-transition-old" + of + "animation-name:-ua-view-transition-fade-out}";
    }
    bool shown = false; // other pictures
    for (auto& [n, p] : t.pictures) {
        if (!p.element) continue;
        const auto c = std::find_if(t.named.begin(), t.named.end(), [&](const CapturedElement& e) { return e.now && static_cast<uint32_t>(e.now->id) == p.element; });
        if (c == t.named.end()) return false;
        if (p.width != c->w || p.height != c->h) doc.dirty_layout = true;
        p.width = c->w, p.height = c->h;
        const bool page = c->now.get() == doc.document_element();
        if (!page || (p.view_x == v.area.x && p.view_y == v.area.y)) continue;
        p.view_x = v.area.x, p.view_y = v.area.y;
        shown = true;
    }
    if (shown) doc.dirty_paint = true;
    if (css == t.css) return true;
    t.sheet = std::make_shared<const Stylesheet>(parse_css(css, media_env()));
    t.css = std::move(css);
    doc.mark_style_dirty(t.root(), true);
    return true;
}

// 7.8 "handle transition frame"
Page::TransitionAnswer Page::step_transition(Document& doc) {
    TransitionState& t = *doc.transition;
    Node* const tree = t.root();
    if (!tree) return TransitionAnswer::Failed;
    const TransitionView v = transition_view(doc);
    // "Paused or running"
    const auto goes_on = [this](const AnimatedPart& part, const RunningAnimation& r) {
        if (r.clock && r.clock->canceled()) return false;
        return moment_of(part, r).phase != AnimationMoment::Phase::After || (r.clock ? r.clock->rate < 0.0 : r.paused);
    };
    const auto script_goes_on = [](const ScriptAnimation& a) { return std::isnan(a.hold) ? !a.told : a.rate > 0.0 ? a.hold < a.end : a.hold > 0.0; };
    bool active = false;
    walk_nodes(tree, true, [&](Node* n) {
        if (const auto it = _animations.find(n); it != _animations.end())
            for (const auto& part : it->second.parts)
                if (part) for (const RunningAnimation& r : part->running) active |= !r.script && goes_on(*part, r);
        if (const auto it = _transitions.find(n); it != _transitions.end())
            for (const auto& part : it->second.parts) active |= !part.empty();
        if (const auto it = _script_animated.find(n); it != _script_animated.end())
            for (const uint64_t id : it->second) if (const auto a = _script_animations.find(id); a != _script_animations.end()) active |= script_goes_on(a->second);
        return !active;
    });
    if (!active) return TransitionAnswer::Done;
    if (!v.layout || v.area.w != t.w || v.area.h != t.h) return TransitionAnswer::Failed;
    return follow_transition(doc, v) ? TransitionAnswer::Goes : TransitionAnswer::Failed;
}

// 7.10 "clear view transition"
void Page::clear_transition(Document& doc) {
    if (!doc.transition) return;
    release_picture(doc);
    for (const CapturedElement& c : doc.transition->named) if (Node* const n = c.now.get()) n->in_transition = false;
    if (Node* const tree = doc.transition->root()) {
        walk_nodes(tree, true, [&](Node* n) { // pseudo-elements that go send no events, as in Chromium
            if (const auto it = _animations.find(n); it != _animations.end())
                for (const auto& part : it->second.parts)
                    if (part) for (const RunningAnimation& r : part->running) note_style_animation_end(n, r.number, true);
            if (const auto it = _transitions.find(n); it != _transitions.end())
                for (const auto& part : it->second.parts)
                    for (const auto& [field, t] : part) note_style_animation_end(n, t.number, true);
            return true;
        });
        tree->set_connected_recursive(false);
        doc.dirty_layout = true;
    }
    doc.transition.reset(); // its nodes leave the styles and the layout when they go
    doc.dirty_paint = true;
}

Page::TransitionAnswer Page::ask_transition(TransitionAsk what, Document& doc) {
    if (!_doc || !doc.document_element() || !in_page(*doc.document_element())) return TransitionAnswer::Failed;
    switch (what) {
    case TransitionAsk::Capture:
        clear_transition(doc);
        return capture_old_state(doc) ? TransitionAnswer::Goes : TransitionAnswer::Failed;
    case TransitionAsk::Activate: return doc.transition ? activate_transition(doc) : TransitionAnswer::Failed;
    case TransitionAsk::Step: return doc.transition ? step_transition(doc) : TransitionAnswer::Failed;
    case TransitionAsk::Clear: clear_transition(doc); break;
    }
    return TransitionAnswer::Done;
}

// "Rendering suppression": what the page showed stays where it was in the window
void Page::hold_picture(TransitionState& t) {
    auto held = _page_dl ? std::make_shared<DisplayList>(*_page_dl) : std::make_shared<DisplayList>();
    flatten_layers(*held, _scroll_y, _scroll_x + _layout_w, _layout_h);
    t.held = std::move(held);
    t.held_x = _scroll_x;
}

void Page::show_held_picture(const TransitionState& t, DisplayList& out) const {
    out.clear_color = _page_dl ? _page_dl->clear_color : Color::rgb(255, 255, 255);
    out.content_height = _content_h;
    const float to[6] = {1.0f, 0.0f, 0.0f, 1.0f, _scroll_x - t.held_x, _scroll_y};
    const Rect window{t.held_x, 0.0f, _layout_w, _layout_h};
    DisplayList::push_transform_into(out.cmds, to, window);
    DisplayList::push_clip_into(out.cmds, window);
    out.cmds.insert(out.cmds.end(), t.held->cmds.begin(), t.held->cmds.end());
    DisplayList::pop_clip_into(out.cmds);
    DisplayList::pop_transform_into(out.cmds);
}

void Page::release_picture(Document& doc) {
    if (!doc.transition || !doc.transition->holds) return;
    doc.transition->holds = false;
    doc.transition->held = nullptr;
    doc.dirty_paint = true;
}

} // namespace brwsr
