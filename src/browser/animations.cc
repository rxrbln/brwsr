// CSS animations and transitions of the page: when they start, what they show, which events they send
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"

#include <algorithm>
#include <cmath>
#include <unordered_set>

namespace brwsr {

namespace {

enum Part : size_t { kElement, kBefore, kAfter };

const ComputedStyle* part_style(const ComputedStyle& st, size_t part) {
    return part == kElement ? &st : part == kBefore ? st.before_style.get() : st.after_style.get();
}

bool wants_animation(const ComputedStyle& st) {
    for (const size_t part : {kElement, kBefore, kAfter}) if (const ComputedStyle* s = part_style(st, part); s && s->animation) return true;
    return false;
}

const Node* parent_of(const Node* n) { return n->parent ? n->parent : n->shadow_host; }

} // namespace

bool Browser::is_animated(const Node* n, const ComputedStyle* st) const { return (st && wants_animation(*st)) || _animations.count(n) > 0 || _script_animated.count(n) > 0; }

// A new number starts an animation, a known one changes its times
uint64_t Browser::set_script_animation(uint64_t id, JsEngine::ScriptAnimation&& a) {
    if (!a.target || !a.timing) return 0;
    auto it = _script_animations.find(id);
    if (it == _script_animations.end()) {
        if (!a.keyframes) return 0;
        it = _script_animations.emplace(++_script_animation_id, ScriptAnimation{}).first;
        it->second.node = NodeRef(a.target);
        _script_animated[a.target].push_back(it->first);
    }
    ScriptAnimation& e = it->second;
    if (!a.keyframes) a.keyframes = std::move(e.keyframes);
    static_cast<JsEngine::ScriptAnimation&>(e) = std::move(a);
    e.told = false;
    if (Node* n = e.node.get(); n && n->connected && n->owner_doc) n->owner_doc->mark_style_dirty(n, false);
    _has_active_animations = true;
    return it->first;
}

void Browser::drop_script_animation(uint64_t id) {
    const auto it = _script_animations.find(id);
    if (it == _script_animations.end()) return;
    Node* n = it->second.node.get();
    _script_animations.erase(it);
    if (const auto of = n ? _script_animated.find(n) : _script_animated.end(); of != _script_animated.end()) {
        std::erase(of->second, id);
        if (of->second.empty()) _script_animated.erase(of);
    }
    if (n && n->connected && n->owner_doc) n->owner_doc->mark_style_dirty(n, false);
}

void Browser::forget_script_animations(const Node* n) {
    const auto it = _script_animated.find(n);
    if (it == _script_animated.end()) return;
    for (const uint64_t id : it->second) _script_animations.erase(id);
    _script_animated.erase(it);
}

const AnimationStyle& Browser::times_of(const AnimatedPart& part, const RunningAnimation& r) const {
    return r.script ? *_script_animations.find(r.script)->second.timing : *part.base.animation.p;
}

// The style of the element as it would be without its animations
ComputedStyle Browser::unanimated_style(const Node* n, const ComputedStyle& shown) const {
    ComputedStyle st = shown;
    if (const auto it = _animations.find(n); it != _animations.end() && it->second.parts[kElement])
        reset_animated(st, it->second.parts[kElement]->base, it->second.parts[kElement]->fields);
    return st;
}

AnimationMoment Browser::moment_of(const AnimatedPart& part, const RunningAnimation& r) const {
    const AnimationStyle& a = times_of(part, r);
    if (r.script) {
        const ScriptAnimation& s = _script_animations.find(r.script)->second;
        AnimationMoment m = animation_moment(a, 0, s.current(_timeline_ms) * 0.001 - a.delays[0], s.rate < 0.0, s.first_iteration);
        m.progress = a.timings[0].at(m.progress);
        return m;
    }
    return animation_moment(a, r.index, (r.paused ? r.time : _anim_time_sec - r.time) - AnimationStyle::at(a.delays, r.index, 0.0f));
}

// Puts the current values of all animations of a part into its style; later ones win.
void Browser::sample_animations(AnimatedPart& part, ComputedStyle& st, float root_font) const {
    reset_animated(st, part.base, part.fields);
    part.fields = {};
    std::erase_if(part.running, [&](const RunningAnimation& r) { return r.script && !_script_animations.count(r.script); });
    for (RunningAnimation& r : part.running) {
        r.shown = moment_of(part, r);
        if (!r.shown.in_effect) continue;
        if (!part.fields) {
            apply_keyframes(st, r.effect, part.base, r.shown.progress, root_font, media_env());
        } else {
            const ComputedStyle below = st;
            apply_keyframes(st, r.effect, below, r.shown.progress, root_font, media_env());
        }
        part.fields |= r.effect.fields;
    }
}

float Browser::root_font_size() const {
    const Node* html = _doc ? _doc->document_element() : nullptr;
    const auto it = html ? _styles.find(html) : _styles.end();
    return it != _styles.end() ? it->second.font_size : 16.0f;
}

void Browser::stop_animations(const Node* n) {
    const auto it = _animations.find(n);
    if (it == _animations.end()) return;
    for (size_t part = 0; part < std::size(it->second.parts); ++part)
        if (it->second.parts[part])
            for (const RunningAnimation& r : it->second.parts[part]->running) note_animation_event(n, part, r, "animationcancel", r.shown.elapsed, _anim_time_sec);
    _animations.erase(it);
}

void Browser::note_animation_event(const Node* n, size_t part, const RunningAnimation& r, const char* type, double elapsed, double due) {
    if (r.script || (type == std::string_view("animationcancel") && r.told != AnimationMoment::Phase::Active)) return;
    _animation_events.push_back({NodeRef(const_cast<Node*>(n)), type, r.name, elapsed, due, part == kElement ? "" : part == kBefore ? "::before" : "::after"});
}

// CSS Scoping 3.3: a name is looked up in the tree of the element and then in those around it. The rules of
// an element's own shadow tree for :host count too.
const KeyframesRule* Browser::find_keyframes(const Node* n, const std::string& name, KeyframesOfTrees& trees) const {
    const auto in_tree = [&](const Node* host) -> const KeyframesRule* { // null for the document
        const auto [it, fresh] = trees.try_emplace(host);
        const auto note = [&](const Stylesheet& sheet) { for (const KeyframesRule& rule : sheet.keyframes) it->second[rule.name] = &rule; }; // the last one counts
        if (fresh && host) for (const Stylesheet* sheet : shadow_tree_sheets(*_doc, host, media_env())) note(*sheet);
        else if (fresh) for (const Stylesheet& sheet : _author_sheets) note(sheet);
        const auto rule = it->second.find(name);
        return rule == it->second.end() ? nullptr : rule->second;
    };
    const auto host_of = [](const Node* of) {
        while (of->parent) of = of->parent;
        return of->shadow_host;
    };
    const Node* host = host_of(n);
    const KeyframesRule* found = in_tree(host);
    if (!found && n->shadow_root) found = in_tree(n);
    while (!found && host) found = in_tree(host = host_of(host));
    return found;
}

// Inside of the outermost <svg>, and not in a <foreignObject>
bool Browser::is_svg_part(const Node* n) const {
    const auto inside = [&](const Node* e) {
        const auto it = e ? _styles.find(e) : _styles.end();
        return it != _styles.end() && it->second.in_svg;
    };
    return inside(n) && inside(n->parent);
}

// Hands the values that animations and transitions give an element to the painting of the picture
void Browser::note_svg_values(const Node* n) {
    FieldSet fields;
    if (const auto it = _animations.find(n); it != _animations.end() && it->second.parts[kElement]) fields = it->second.parts[kElement]->fields;
    if (const auto it = _transitions.find(n); it != _transitions.end()) for (const auto& t : it->second) fields |= FieldSet::of(t.first);
    const auto sit = _styles.find(n);
    if (!fields || sit == _styles.end() || !is_svg_part(n)) {
        if (n->svg_shown && n->owner_doc) ++n->owner_doc->_svg_gen;
        n->svg_shown.reset();
        _svg_shown.erase(n);
        return;
    }
    if (n->owner_doc) ++n->owner_doc->_svg_gen;
    if (!n->svg_shown) n->svg_shown = std::make_unique<std::vector<std::pair<std::string, std::string>>>();
    n->svg_shown->clear();
    svg_field_values(sit->second, fields, *n->svg_shown);
    _svg_shown.insert(n);
}

// The picture around a changed element is to be drawn again, and those that refer to it. False if that takes a layout.
bool Browser::mark_svg(const Node* n) {
    const Node* svg = outer_svg(n);
    if (!_layout || !svg) return false;
    if (!_svg_users) _svg_users = std::make_unique<SvgUsers>(svg_users(*_layout));
    if (_svg_users->masks.count(svg)) return false;
    _marked_svgs.insert(svg);
    if (const auto it = _svg_users->by_svg.find(svg); it != _svg_users->by_svg.end()) _marked_svgs.insert(it->second.begin(), it->second.end());
    return true;
}

// Draws those near the view. The others wait for it, and for the end of the animations.
bool Browser::draw_marked_svgs() {
    if (_marked_svgs.empty() || !_layout || _layout_node_died || _doc->dirty_layout) return false;
    const float w = static_cast<float>(_layout_w), h = static_cast<float>(_layout_h);
    const bool running = _has_active_animations || !_transitions.empty();
    bool drawn = false;
    for (auto it = _marked_svgs.begin(); it != _marked_svgs.end();) {
        auto* box = const_cast<LayoutBox*>(_layout->find_box(*it));
        bool near = false;
        if (Rect r; box && _layout->screen_rect(*it, r)) {
            float sx = _scroll_x, sy = _scroll_y;
            scrolled_by(*_layout, _styles, *it, sx, sy);
            near = r.x + r.w > sx - w && r.x < sx + 2.0f * w && r.y + r.h > sy - h && r.y < sy + 2.0f * h;
        }
        if (box && !near && running) {
            ++it;
            continue;
        }
        if (box) draw_svg_box(*box, _fonts, !near ? SvgDrawing::Later : running ? SvgDrawing::Once : SvgDrawing::Now);
        drawn |= box != nullptr;
        it = _marked_svgs.erase(it);
    }
    return drawn;
}

// Starts, keeps or stops the animations of an element after a restyle and shows their values.
// Returns whether something changed that its children inherit.
bool Browser::update_animations_of(const Node* n, ComputedStyle& st, KeyframesOfTrees& keyframes, Recolored& recolored) {
    const auto scripted = _script_animated.find(n);
    if (!wants_animation(st) && scripted == _script_animated.end()) {
        stop_animations(n);
        return false;
    }
    const float root_font = root_font_size();
    AnimatedElement& e = _animations[n];
    e.depth = 0;
    for (const Node* p = parent_of(n); p; p = parent_of(p)) ++e.depth;
    const Node* parent = parent_of(n);
    const auto pit = parent ? _styles.find(parent) : _styles.end();
    const ComputedStyle before = st;

    for (size_t i = 0; i < std::size(e.parts); ++i) {
        std::unique_ptr<AnimatedPart>& part = e.parts[i];
        const ComputedStyle* base = part_style(before, i);
        std::vector<RunningAnimation> old;
        if (part) old = std::move(part->running);
        std::vector<uint64_t> scripts;
        if (base && scripted != _script_animated.end())
            for (const uint64_t id : scripted->second)
                if (_script_animations.find(id)->second.pseudo == (i == kElement ? "" : i == kBefore ? "::before" : "::after")) scripts.push_back(id);
        if (base && (base->animation || !scripts.empty())) {
            if (!part) part = std::make_unique<AnimatedPart>();
            part->base = *base;
            part->running.clear();
            part->fields = {};
            static const AnimationStyle none;
            const AnimationStyle& a = base->animation ? *base->animation.p : none;
            const ComputedStyle* above = i != kElement ? &before : pit != _styles.end() ? &pit->second : nullptr;
            for (size_t k = 0; k < a.names.size(); ++k) {
                const KeyframesRule* rule = a.names[k].empty() ? nullptr : find_keyframes(n, a.names[k], keyframes);
                if (!rule) continue;
                const bool paused = AnimationStyle::at(a.paused, k, false);
                RunningAnimation r;
                const auto same = std::find_if(old.begin(), old.end(), [&](const RunningAnimation& o) { return o.name == a.names[k]; });
                if (same != old.end()) {
                    r = std::move(*same);
                    old.erase(same);
                    if (r.paused != paused) r.time = _anim_time_sec - r.time; // from the start to the time that passed, or back
                } else {
                    r.name = a.names[k];
                    r.time = paused ? 0.0 : _anim_time_sec;
                }
                r.paused = paused;
                r.index = k;
                r.effect = make_keyframe_effect(*rule, AnimationStyle::at(a.timings, k, TimingFunction{}), AnimationStyle::at(a.compositions, k, AnimationComposition::Replace), *base, above, root_font, media_env());
                part->running.push_back(std::move(r));
            }
            for (const uint64_t id : scripts) {
                RunningAnimation r;
                r.script = id;
                TimingFunction even;
                even.kind = TimingFunction::Kind::Linear;
                r.effect = make_keyframe_effect(*_script_animations.find(id)->second.keyframes, even, AnimationComposition::Replace, *base, above, root_font, media_env());
                part->running.push_back(std::move(r));
            }
        } else {
            part.reset();
        }
        for (const RunningAnimation& r : old) note_animation_event(n, i, r, "animationcancel", r.shown.elapsed, _anim_time_sec);
        if (!part) continue;
        if (i == kElement) {
            sample_animations(*part, st, root_font);
        } else {
            auto ps = std::make_shared<ComputedStyle>(*base);
            sample_animations(*part, *ps, root_font);
            (i == kBefore ? st.before_style : st.after_style) = std::move(ps);
        }
    }
    const Color color = st.color;
    st.color = before.color;
    set_animated_color(n, color, recolored);
    return inherited_values_differ(before, st);
}

// Brings the animations in line with the new styles of the given subtrees. Lists the elements whose children have to be styled again.
std::vector<Node*> Browser::update_animations(const std::vector<Node*>& roots, Recolored& recolored) {
    KeyframesOfTrees keyframes;
    std::vector<Node*> again;
    for (Node* root : roots) {
        walk_nodes(root, true, [&](Node* n) {
            if (!n->is_element()) return;
            const auto it = _styles.find(n);
            if (it == _styles.end() || it->second.display == Display::None) stop_animations(n);
            else if (is_animated(n, &it->second) && update_animations_of(n, it->second, keyframes, recolored)) again.push_back(n);
        });
    }
    _animated_nodes.clear();
    for (const auto& [n, e] : _animations) _animated_nodes.push_back(n);
    // Outer elements first: the animation of an inner one replaces the color that it inherits
    std::sort(_animated_nodes.begin(), _animated_nodes.end(), [&](const Node* a, const Node* b) {
        const int x = _animations.find(a)->second.depth, y = _animations.find(b)->second.depth;
        return x != y ? x < y : a->id < b->id;
    });
    _has_active_animations = !_animated_nodes.empty() || !_animation_events.empty();
    return again;
}

// Notes the events for what happened since the last ones (CSS Animations 1, 4.2)
void Browser::note_animation_progress(const Node* n, size_t part_index, const AnimatedPart& part, RunningAnimation& r) {
    if (r.script) return;
    using Phase = AnimationMoment::Phase;
    const AnimationStyle& a = *part.base.animation.p;
    const double duration = AnimationStyle::at(a.durations, r.index, 0.0f), iterations = AnimationStyle::at(a.iterations, r.index, 1.0f);
    const double total = duration > 0.0 && iterations > 0.0 ? duration * iterations : 0.0;
    const AnimationMoment& m = r.shown;
    const double delay = AnimationStyle::at(a.delays, r.index, 0.0f), start = _anim_time_sec - m.elapsed; // of the active time
    if (r.told == Phase::Before && m.phase != Phase::Before) {
        const double skipped = std::min(std::max(0.0, -delay), total);
        note_animation_event(n, part_index, r, "animationstart", skipped, start + skipped);
    }
    if (m.phase == Phase::After && r.told != Phase::After) note_animation_event(n, part_index, r, "animationend", total, start + total);
    else if (m.phase == Phase::Active && r.told == Phase::Active && m.iteration != r.told_iteration)
        note_animation_event(n, part_index, r, "animationiteration", m.iteration * duration, start + m.iteration * duration);
    r.told = m.phase;
    r.told_iteration = m.iteration;
}

// Shows new opacity and transforms without layout. Boxes that are only translated are moved by move_animated_boxes().
bool Browser::show_effects(const Node* n, const ComputedStyle& old, const ComputedStyle& st) {
    LayoutBox* box = const_cast<LayoutBox*>(_layout->find_box(n));
    if (!box || box->inline_fragment || !same_transform(box->style, old)) return false;
    if (!same_transform(old, st)) {
        const Rect& r = box->border_box;
        if (!box->style.has_any_transform() || !st.has_any_transform()) return false; // it contains fixed boxes, or not
        const Mat4 to = st.transform_matrix(r.x, r.y, r.w, r.h);
        const bool moves = ComputedStyle::is_pure_translation(to);
        // Steps of 1/64 px, which floats add without an error that grows from frame to frame
        const float dx = std::round(((moves ? static_cast<float>(to.m[0][3]) : 0.0f) - box->moved_x) * 64.0f) / 64.0f;
        const float dy = std::round(((moves ? static_cast<float>(to.m[1][3]) : 0.0f) - box->moved_y) * 64.0f) / 64.0f;
        if (dx != 0.0f || dy != 0.0f) {
            if (box->is_sticky) return false;
            _box_moves.push_back({box, dx, dy});
        }
    }
    copy_effects(box->style, st);
    return true;
}

void Browser::move_animated_boxes() {
    if (_box_moves.empty()) return;
    move_boxes(_box_moves);
    _content_w = std::max(_layout->border_box.w, _layout->scroll_w);
    _content_h = std::max(_layout->border_box.h, _layout->scroll_h);
    _layout_notified = false; // observers and regions that scroll go by the new places
    _js.layout_changed();
}

// Stands still within a frame, but does not stay behind when there was none for long
double Browser::timeline_ms() {
    if (const double now = _js.page_time_ms(); now > _timeline_ms + 1000.0 / 60.0) _timeline_ms = now;
    return _timeline_ms;
}

bool Browser::tick_css_animations(float dt_sec) {
    _anim_time_sec += dt_sec;
    _timeline_ms = _js.page_time_ms() + (_headless ? dt_sec * 1000.0 : 0.0); // virtual time goes on behind this
    if (!_doc || !_has_active_animations) return false;
    bool any_changed = false, svg_changed = false, running = false;
    bool keep_layout = _layout && !_layout_node_died && !_doc->dirty_layout;
    std::vector<const Node*> repaint;
    Recolored recolored;
    const float root_font = root_font_size();
    for (const Node* n : _animated_nodes) {
        const auto it = _animations.find(n);
        const auto sit = _styles.find(n);
        if (it == _animations.end() || sit == _styles.end()) continue;
        ComputedStyle& st = sit->second;
        for (size_t i = 0; i < std::size(it->second.parts); ++i) {
            AnimatedPart* part = it->second.parts[i].get();
            const ComputedStyle* shown = part_style(st, i);
            if (!part || !shown) continue;
            bool moved = false;
            for (const RunningAnimation& r : part->running) {
                if (r.script && !_script_animations.count(r.script)) { // the next restyle takes it out
                    moved = true;
                    continue;
                }
                const AnimationMoment m = moment_of(*part, r);
                running |= !r.script && !r.paused && m.phase != AnimationMoment::Phase::After;
                moved |= m.in_effect != r.shown.in_effect || m.phase != r.shown.phase || m.iteration != r.shown.iteration || (m.in_effect && m.progress != r.shown.progress);
            }
            FieldSet fields = part->fields;
            for (const RunningAnimation& r : part->running) fields |= r.effect.fields;
            if (moved && i == kElement && is_svg_part(n)) {
                const ComputedStyle old = st;
                sample_animations(*part, st, root_font);
                if (st != old) {
                    note_svg_values(n);
                    svg_changed = true;
                    keep_layout = keep_layout && mark_svg(n);
                    if (inherited_values_differ(old, st) || old.color != st.color) restyle_children(n);
                }
            } else if (moved && i == kElement && are_effects(fields)) {
                copy_effects(_old_effects, st);
                sample_animations(*part, st, root_font);
                if (st.opacity != _old_effects.opacity || !same_transform(st, _old_effects)) {
                    any_changed = true;
                    keep_layout = keep_layout && show_effects(n, _old_effects, st);
                }
            } else if (moved) {
                const ComputedStyle old = st;
                if (i == kElement) {
                    sample_animations(*part, st, root_font);
                } else {
                    auto ps = std::make_shared<ComputedStyle>(*shown);
                    sample_animations(*part, *ps, root_font);
                    if (*ps != *shown) (i == kBefore ? st.before_style : st.after_style) = std::move(ps);
                }
                if (st != old) {
                    any_changed = true;
                    const Color color = st.color;
                    st.color = old.color;
                    keep_layout = keep_layout && show_animated_style(n, old, repaint);
                    set_animated_color(n, color, recolored);
                    if (inherited_values_differ(old, st)) restyle_children(n);
                }
            }
            for (RunningAnimation& r : part->running) note_animation_progress(n, i, *part, r);
        }
    }
    // With or without a box, each one comes to its end
    for (auto& [id, a] : _script_animations) {
        if (!a.runs()) continue;
        const double now = a.current(_timeline_ms);
        a.told = a.rate > 0.0 ? now >= a.end : a.rate < 0.0 && now <= 0.0;
        if (a.told) _script_ends.push_back(id);
        running = true;
    }
    _has_active_animations = running;
    if (keep_layout ? draw_marked_svgs() : svg_changed) any_changed = true;
    if (any_changed) {
        if (!keep_layout || !repaint_in_place(repaint) || !recolor_boxes(recolored)) _doc->dirty_layout = true;
        else move_animated_boxes();
        _box_moves.clear();
        _doc->dirty_paint = true;
    }
    return any_changed;
}

// By the time when they were due, then in tree order; a transition runs a frame before it starts
void Browser::send_animation_events() {
    for (const uint64_t id : std::exchange(_script_ends, {}))
        if (const auto it = _script_animations.find(id); it != _script_animations.end() && it->second.told && it->second.node) _js.script_animation_ended(it->second.node.get(), id);
    if (_animation_events.empty()) return;
    std::vector<AnimationEvent> events = std::exchange(_animation_events, {});
    std::vector<std::pair<const AnimationEvent*, std::vector<size_t>>> order; // with the way from the root
    for (const AnimationEvent& ev : events) {
        if (!ev.node) continue;
        std::vector<size_t> path;
        for (const Node* n = ev.node.get(); n && events.size() > 1; n = parent_of(n)) path.push_back(n->parent ? n->parent->children.index_of(n) : 0);
        std::reverse(path.begin(), path.end());
        order.emplace_back(&ev, std::move(path));
    }
    // At the same time the old transition ends before the new one runs
    auto rank = [](std::string_view type) { return type == "transitioncancel" ? 0 : type == "transitionrun" ? 1 : 2; };
    std::stable_sort(order.begin(), order.end(), [&](const auto& a, const auto& b) {
        const auto x = std::llround(a.first->due * 1e6), y = std::llround(b.first->due * 1e6);
        const int ra = rank(a.first->type), rb = rank(b.first->type);
        return x != y ? x < y : ra != rb ? ra < rb : a.second < b.second;
    });
    for (const auto& [ev, path] : order)
        if (ev->node && ev->node->connected) _js.dispatch_animation_event(ev->node.get(), ev->type, ev->name, ev->elapsed, ev->pseudo);
}

// Loading lets time go by without frames
void Browser::pass_load_time(double ms, int64_t budget_ms) {
    const float dt = static_cast<float>(ms * 0.001);
    tick_css_animations(dt);
    tick_css_transitions();
    send_animation_events();
    _js.tick_timers(ms, budget_ms);
}

void Browser::note_transition_event(const Node* n, size_t field, const char* type, double elapsed, double due) {
    _animation_events.push_back({NodeRef(const_cast<Node*>(n)), type, std::string(field_name(field)), elapsed, due, ""});
}

bool Browser::is_in_transition(const Node* n, std::string_view property) const {
    const auto it = _transitions.find(n);
    if (it == _transitions.end()) return false;
    const FieldSet fields = transition_fields(property);
    return std::any_of(it->second.begin(), it->second.end(), [&](const auto& t) { return fields.has(t.first); });
}

// Starts, keeps, turns or ends the transitions of an element after a restyle (CSS Transitions 1, 3)
void Browser::update_transitions_of(const Node* n, const ComputedStyle& before, std::unordered_map<const Node*, ComputedStyle>& shown_before, Recolored& recolored,
                                    std::vector<const Node*>& inheriting) {
    const auto sit = _styles.find(n);
    ElementTransitions running;
    if (const auto it = _transitions.find(n); it != _transitions.end()) {
        running = std::move(it->second);
        _transitions.erase(it);
    }
    auto cancel = [&](const std::pair<const size_t, RunningTransition>& t) {
        note_transition_event(n, t.first, "transitioncancel", std::clamp(_anim_time_sec - t.second.start, 0.0, t.second.duration), _anim_time_sec);
    };
    if (sit == _styles.end() || before.display == Display::None || sit->second.display == Display::None) {
        for (const auto& t : running) cancel(t);
        return;
    }
    ComputedStyle& st = sit->second;
    const auto after = std::make_shared<const ComputedStyle>(st);
    std::shared_ptr<const ComputedStyle> from;
    static const TransitionStyle none;
    const TransitionStyle& list = after->transition.p ? *after->transition.p : none;
    std::vector<FieldSet> covers; // by the items of the list
    for (const std::string& p : list.properties) covers.push_back(transition_fields(p));
    if (list.properties.empty()) covers.push_back(transition_fields("all"));

    const float root_font = root_font_size();
    const FieldSet differing = differing_fields(before, *after);
    FieldSet todo = differing;
    for (const auto& [field, t] : running) todo |= FieldSet::of(field);
    for (size_t field = 0; field < FieldSet::kSize; ++field) {
        const FieldSet bit = FieldSet::of(field);
        if (!todo.has(field)) continue;
        size_t item = covers.size();
        while (item > 0 && !(covers[item - 1].has(field))) --item; // the last one counts
        const auto old = running.find(field);
        const bool was_running = old != running.end();
        if (was_running && item > 0 && !differing_fields(*old->second.to, *after).has(field)) continue; // same goal
        RunningTransition t;
        double delay = 0.0;
        if (item > 0) {
            t.duration = AnimationStyle::at(list.durations, item - 1, 0.0f);
            delay = AnimationStyle::at(list.delays, item - 1, 0.0f);
            t.timing = AnimationStyle::at(list.timings, item - 1, TimingFunction{});
        }
        ComputedStyle probe = *after;
        const bool starts = differing.has(field) && t.duration + delay > 0.0 && mix_fields(probe, before, *after, bit, 0.5f, root_font, media_env());
        if (starts && was_running && !differing_fields(*old->second.from, *after).has(field)) {
            // Back to where it came from: only as long as it was on the way
            const RunningTransition& o = old->second;
            const double way = o.duration > 0.0 ? o.timing.at(static_cast<float>(std::clamp((_anim_time_sec - o.start) / o.duration, 0.0, 1.0))) : 1.0;
            t.shortened = std::clamp(std::fabs(way * o.shortened + 1.0 - o.shortened), 0.0, 1.0);
            t.duration *= t.shortened;
            if (delay < 0.0) delay *= t.shortened;
        }
        if (was_running) {
            cancel(*old);
            running.erase(old);
        }
        if (!starts) continue;
        if (!from) from = std::make_shared<const ComputedStyle>(before);
        t.from = from;
        t.to = after;
        t.start = _anim_time_sec + delay;
        t.skipped = std::clamp(-delay, 0.0, t.duration);
        note_transition_event(n, field, "transitionrun", std::clamp(-delay, 0.0, t.duration), _anim_time_sec);
        running.emplace(field, std::move(t));
    }
    if (running.empty()) return;
    if (_layout) shown_before.emplace(n, before);
    show_transitions(st, running, root_font);
    const Color color = st.color;
    st.color = after->color;
    _transitions[n] = std::move(running);
    set_animated_color(n, color, recolored);
    if (inherited_values_differ(*after, st)) inheriting.push_back(n);
}

void Browser::show_transitions(ComputedStyle& st, const ElementTransitions& running, float root_font) const {
    for (const auto& [field, t] : running) {
        const double passed = _anim_time_sec - t.start;
        const float way = passed < 0.0 ? 0.0f : passed >= t.duration ? 1.0f : t.timing.at(static_cast<float>(passed / t.duration));
        mix_fields(st, *t.from, *t.to, FieldSet::of(field), way, root_font, media_env());
    }
}

bool Browser::tick_css_transitions() {
    if (!_doc || _transitions.empty()) return false;
    bool any_changed = false, svg_changed = false, keep_layout = _layout && !_layout_node_died && !_doc->dirty_layout;
    std::vector<const Node*> repaint;
    Recolored recolored;
    const float root_font = root_font_size();
    for (auto it = _transitions.begin(); it != _transitions.end();) {
        const Node* n = it->first;
        const auto sit = _styles.find(n);
        if (sit == _styles.end()) {
            it = _transitions.erase(it);
            continue;
        }
        ComputedStyle& st = sit->second;
        FieldSet fields;
        for (const auto& entry : it->second) fields |= FieldSet::of(entry.first);
        const bool svg_part = is_svg_part(n);
        if (svg_part) {
            const ComputedStyle old = st;
            show_transitions(st, it->second, root_font);
            if (st != old) {
                svg_changed = true;
                keep_layout = keep_layout && mark_svg(n);
                if (inherited_values_differ(old, st) || old.color != st.color) restyle_children(n);
            }
        } else if (are_effects(fields)) {
            copy_effects(_old_effects, st);
            show_transitions(st, it->second, root_font);
            if (st.opacity != _old_effects.opacity || !same_transform(st, _old_effects)) {
                any_changed = true;
                keep_layout = keep_layout && show_effects(n, _old_effects, st);
            }
        } else if (const ComputedStyle old = st; show_transitions(st, it->second, root_font), st != old) {
            any_changed = true;
            const Color color = st.color;
            st.color = old.color;
            keep_layout = keep_layout && show_animated_style(n, old, repaint);
            set_animated_color(n, color, recolored);
            if (inherited_values_differ(old, st)) restyle_children(n);
        }
        for (auto entry = it->second.begin(); entry != it->second.end();) {
            RunningTransition& t = entry->second;
            if (!t.told && _anim_time_sec >= t.start) {
                note_transition_event(n, entry->first, "transitionstart", std::max(0.0, t.skipped), t.start + std::max(0.0, t.skipped));
                t.told = true;
            }
            const bool ended = _anim_time_sec >= t.start + t.duration;
            if (ended) note_transition_event(n, entry->first, "transitionend", t.duration, t.start + t.duration);
            entry = ended ? it->second.erase(entry) : std::next(entry);
        }
        it = it->second.empty() ? _transitions.erase(it) : std::next(it);
        if (svg_part) note_svg_values(n);
    }
    if (keep_layout ? draw_marked_svgs() : svg_changed) any_changed = true;
    if (any_changed) {
        if (!keep_layout || !repaint_in_place(repaint) || !recolor_boxes(recolored)) _doc->dirty_layout = true;
        else move_animated_boxes();
        _box_moves.clear();
        _doc->dirty_paint = true;
    }
    return any_changed;
}

void Browser::restyle_children(const Node* n) {
    auto mark = [&](const Node* parent) {
        for (const auto& ch : parent->children) {
            if (!ch->is_element()) continue;
            _doc->note_dirty_subtree(ch.get());
        }
    };
    mark(n);
    if (n->shadow_root) mark(n->shadow_root.get());
}

} // namespace brwsr
