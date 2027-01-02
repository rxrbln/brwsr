// CSS animations and transitions of the page: when they start, what they show, which events they send
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"

#include <algorithm>
#include <cmath>
#include <unordered_set>

namespace brwsr {

namespace {

// Those of form controls are elements of a shadow tree, which script does not see
constexpr bool is_part_of_control(size_t part) { return part == kFileButton || part == kPlaceholder; }

bool wants_animation(const ComputedStyle& st) {
    for (size_t part = 0; part < kStyleParts; ++part) if (const ComputedStyle* s = part_style(st, part); s && s->animation) return true;
    return false;
}

const Node* parent_of(const Node* n) { return n->parent ? n->parent : n->shadow_host; }

} // namespace

bool Page::is_animated(const Node* n, const ComputedStyle* st) const { return (st && wants_animation(*st)) || _animations.count(n) > 0 || _script_animated.count(n) > 0; }

// A new number starts an animation, a known one changes its times
uint64_t Page::set_script_animation(uint64_t id, JsEngine::ScriptAnimation&& a) {
    if (!a.target || !a.timing) return 0;
    if (Node* const part = named_transition_part(*a.target->owner_doc, a.pseudo)) a.target = part, a.pseudo.clear();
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

void Page::drop_script_animation(uint64_t id) {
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

void Page::forget_script_animations(const Node* n) {
    const auto it = _script_animated.find(n);
    if (it == _script_animated.end()) return;
    for (const uint64_t id : it->second) _script_animations.erase(id);
    _script_animated.erase(it);
}

Page::TimesOf Page::times_of(const AnimatedPart& part, const RunningAnimation& r) const {
    if (r.script) return {*_script_animations.find(r.script)->second.timing, 0};
    if (r.own_times) return {*r.own_times, 0};
    return {*part.base.animation.p, r.index};
}

// The options that a script set, the others as the style has them
std::shared_ptr<const AnimationStyle> Page::changed_times(const AnimationStyle& style, size_t index, const TimingFunction& easing, const JsEngine::EffectChange& change) {
    using C = JsEngine::EffectChange;
    AnimationStyle own = *change.timing;
    const auto keep = [&](C::Option option, auto& list, const auto& of, const auto& initial) { if (!(change.options & option)) list = {AnimationStyle::at(of, index, initial)}; };
    keep(C::Duration, own.durations, style.durations, AnimationStyle::kAutoDuration);
    keep(C::Delay, own.delays, style.delays, 0.0);
    keep(C::Iterations, own.iterations, style.iterations, 1.0);
    keep(C::Direction, own.directions, style.directions, AnimationDirection::Normal);
    keep(C::Fill, own.fills, style.fills, AnimationFill::None);
    if (!(change.options & C::Easing)) own.timings = {easing};
    return std::make_shared<const AnimationStyle>(std::move(own));
}

// The style of the element as it would be without its animations
ComputedStyle Page::unanimated_style(const Node* n, const ComputedStyle& shown) const {
    ComputedStyle st = shown;
    const auto it = _animations.find(n);
    if (it == _animations.end()) return st;
    for (size_t part = 0; part < kStyleParts; ++part) {
        const AnimatedPart* const a = it->second.parts[part].get();
        if (!a || !part_style(st, part)) continue;
        const auto own = part ? std::make_shared<ComputedStyle>(*part_style(st, part)) : nullptr;
        reset_animated(part ? *own : st, a->base, a->fields);
        if (part) set_part_style(st, part, own);
    }
    return st;
}

AnimationMoment Page::moment_of(const AnimatedPart& part, const RunningAnimation& r) const {
    const auto [a, index] = times_of(part, r);
    if (r.script) {
        const ScriptAnimation& s = _script_animations.find(r.script)->second;
        AnimationMoment m = animation_moment(a, 0, s.current(_timeline_ms) * 0.001 - a.delays[0], s.rate < 0.0, s.first_iteration);
        m.progress = a.timings[0].at(m.progress);
        return m;
    }
    if (r.clock && r.clock->canceled()) return {};
    const double first = r.change ? r.change->first_iteration : 0.0;
    const auto eased = [&](AnimationMoment m) {
        if (r.change) m.progress = a.timings[0].at(m.progress);
        return m;
    };
    using State = RunningAnimation::Line::State;
    if (r.line.state != State::Time && !r.clock) {
        const double delay = AnimationStyle::at(a.delays, index, 0.0), iterations = AnimationStyle::at(a.iterations, index, 1.0);
        if (r.line.state == State::Missing) return animation_moment(a, index, -delay); // time stands still
        if (r.line.state != State::Moves) return {};
        // What takes time fills the range by its share of the whole
        const bool even = AnimationStyle::at(a.durations, index, AnimationStyle::kAutoDuration) < 0.0, endless = std::isinf(iterations);
        const double one = endless || iterations <= 0.0 ? 0.0 : even ? 1.0 / iterations : a.duration_at(index), from = even ? 0.0 : delay;
        AnimationMoment m = animation_moment(a, index, r.line.progress * std::max(0.0, from + (endless ? 0.0 : one * iterations)) - from, false, first, one);
        if (r.line.at_end && m.phase == AnimationMoment::Phase::After) m.phase = AnimationMoment::Phase::Active, m.in_effect = true;
        return eased(m);
    }
    if (r.clock) return eased(animation_moment(a, index, r.clock->current(_timeline_ms) * 0.001 - AnimationStyle::at(a.delays, index, 0.0f), r.clock->rate < 0.0, first));
    return eased(animation_moment(a, index, (r.paused ? r.time : _anim_time_sec - r.time) - AnimationStyle::at(a.delays, index, 0.0), false, first));
}

namespace {

bool is_scroller(const ComputedStyle& st) {
    const auto scrolls = [](Overflow o) { return o != Overflow::Visible && o != Overflow::Clip; };
    return scrolls(st.overflow_x) || scrolls(st.overflow_y);
}

// The nearest one that moves `n`, null for the viewport
const Node* scroller_around(const Node* n, const StyleMap& styles) {
    const auto position = [&](const Node* of) { const auto it = styles.find(of); return it == styles.end() ? Position::Static : it->second.position; };
    Position own = position(n);
    for (const Node* p = flat_parent(n); p && !p->is_root_or_body(); p = flat_parent(p)) {
        const auto it = styles.find(p);
        if (it == styles.end() || it->second.display == Display::Contents) continue;
        const bool fixed = contains_fixed(p, it->second);
        if (own == Position::Fixed ? !fixed : own == Position::Absolute && !fixed && it->second.position == Position::Static) continue;
        if (is_scroller(it->second)) return p;
        own = it->second.position;
    }
    return nullptr;
}

// The place of `name` in the timelines of an element, those of scrollers first; the last one counts
struct LineOf { bool found = false, view = false; size_t index = 0; };
LineOf line_named(const ComputedStyle& st, const std::string& name) {
    if (!st.scroll) return {};
    const NamedTimelines& t = st.scroll->timelines;
    for (const bool view : {false, true}) {
        const auto& names = view ? t.view : t.scroll;
        for (size_t i = names.size(); i-- > 0;) if (names[i] == name) return {true, view, i};
    }
    return {};
}

} // namespace

// Where the scroller of the timeline is now, in the range of the animation (Scroll-driven Animations 1)
void Page::follow_scroller(const Node* n, const AnimatedPart& part, RunningAnimation& r, const StyleScope& at) {
    using State = RunningAnimation::Line::State;
    RunningAnimation::Line& line = r.line;
    if (!at.layout || !at.styles || (r.paused && line.state == State::Moves) || (!at.frame && _layout_node_died)) return;
    const AnimationTimelines& all = *part.base.animation.p->timelines.p;
    TimelineUse use = AnimationTimelines::at(all.uses, r.index);
    const auto style = [&](const Node* of) { const auto it = at.styles->find(of); return it == at.styles->end() ? nullptr : &it->second; };
    const Node* subject = n;
    line.at_end = false;
    line.state = State::Missing;
    if (use.kind == TimelineUse::Kind::None) return;
    const Node* scroller = nullptr;
    if (use.kind == TimelineUse::Kind::Named) {
        LineOf found;
        for (subject = n; subject && !found.found; subject = found.found ? subject : parent_of(subject)) {
            const ComputedStyle* st = style(subject);
            if (!st || !st->scroll) continue;
            if (found = line_named(*st, use.name); found.found) break;
            const NamedTimelines& t = st->scroll->timelines;
            if (!t.scope_all && std::find(t.scope.begin(), t.scope.end(), use.name) == t.scope.end()) continue;
            // One element inside of the scope gives the name
            Node* owner = line.owner.get();
            const ComputedStyle* os = owner && owner->connected ? style(owner) : nullptr;
            if (!os || !line_named(*os, use.name).found) {
                if (line.looked == at.doc->layout_round) return;
                line.looked = at.doc->layout_round;
                size_t count = 0;
                walk_nodes(const_cast<Node*>(subject), false, [&](Node* d) {
                    if (const ComputedStyle* st = d->is_element() ? style(d) : nullptr; st && line_named(*st, use.name).found) owner = d, ++count;
                });
                line.owner = count == 1 ? NodeRef(owner) : NodeRef();
                if (count != 1) return;
                os = style(owner);
            }
            subject = owner;
            found = line_named(*os, use.name);
            break;
        }
        if (!found.found) return;
        const NamedTimelines& t = style(subject)->scroll->timelines;
        const auto& axes = found.view ? t.view_axes : t.scroll_axes;
        use.axis = axes.empty() ? TimelineAxis::Block : axes[found.index % axes.size()];
        if (found.view && !t.insets.empty()) std::tie(use.inset_start, use.inset_end) = t.insets[found.index % t.insets.size()];
        use.kind = found.view ? TimelineUse::Kind::View : TimelineUse::Kind::Scroll;
        use.scroller = TimelineUse::Scroller::Self;
    }
    const bool view = use.kind == TimelineUse::Kind::View;
    line.state = State::Still;
    if (!view && use.scroller == TimelineUse::Scroller::Self) {
        scroller = subject->is_root_or_body() ? nullptr : subject;
        if (const ComputedStyle* st = style(subject); scroller && (!st || !is_scroller(*st))) return;
    } else if (view || use.scroller == TimelineUse::Scroller::Nearest) {
        scroller = scroller_around(subject, *at.styles);
    }

    const LayoutBox* box = scroller ? at.layout->find_box(scroller) : at.layout;
    const Node* const styled = scroller ? scroller : at.doc->document_element();
    const ComputedStyle* const st = styled ? style(styled) : nullptr;
    if (!box || !st || (scroller && box->inline_fragment)) return;
    const bool sideways = st->writing_mode != WritingMode::HorizontalTb;
    const bool across = use.axis == TimelineAxis::X || use.axis == (sideways ? TimelineAxis::Block : TimelineAxis::Inline);
    Rect port, range;
    float x = 0.0f, y = 0.0f;
    if (scroller) {
        port = box->padding_box();
        range = box->scroll_range();
        x = scroller->scroll_left, y = scroller->scroll_top;
    } else {
        const auto frame = at.frame ? _iframes.find(at.frame) : _iframes.end();
        const bool page = frame == _iframes.end();
        port = {0.0f, 0.0f, page ? _layout_w : static_cast<float>(frame->second.width), page ? _layout_h : static_cast<float>(frame->second.height)};
        range = {0.0f, 0.0f, std::max(0.0f, std::max(box->border_box.w, box->scroll_w) - port.w), std::max(0.0f, std::max(box->border_box.h, box->scroll_h) - port.h)};
        x = page ? _scroll_x : 0.0f, y = page ? _scroll_y : frame->second.scroll_y;
    }
    const double max = across ? range.w : range.h, now = std::min<double>(max, std::fabs(across ? x : y));
    if (max <= 0.0) return;
    const double size = across ? port.w : port.h;
    const MediaEnv& env = at.env;
    const float root_font = root_font_size(at);
    const auto length = [&](const Length& l, double of) { return static_cast<double>(l.resolve(static_cast<float>(of), part.base.font_size, root_font, env.vw, env.vh)); };
    double start = 0.0, extent = 0.0, near = 0.0, far = size; // the subject; the part of the port that counts
    if (view) {
        Rect b;
        if (!at.layout->node_rect(subject, b)) return;
        // Without the transforms, as far as they moved boxes
        const LayoutBox* of = at.layout->find_box(subject);
        for (const LayoutBox* m = of; m && m != box; m = m->parent) b.x -= m->moved_x, b.y -= m->moved_y;
        const bool back = across ? range.x < 0.0f : range.y < 0.0f;
        const double first = across ? b.x - port.x : b.y - port.y, width = across ? b.w : b.h;
        start = (back ? size - first - width : first) + (scroller ? std::fabs(across ? box->scroll_left : box->scroll_top) : 0.0);
        extent = width;
        const Edges* pads = st->scroll ? &st->scroll->padding : nullptr;
        const auto inset = [&](const Length& l, const Length* pad) { return !l.is_auto() ? length(l, size) : pad && !pad->is_auto() ? length(*pad, size) : 0.0; };
        near = inset(use.inset_start, pads ? across ? back ? &pads->right : &pads->left : &pads->top : nullptr);
        far = size - inset(use.inset_end, pads ? across ? back ? &pads->left : &pads->right : &pads->bottom : nullptr);
    }
    const double enter = start - far, leave = start + extent - near; // cover
    const double inner = std::min(start + extent - far, start - near), outer = std::max(start + extent - far, start - near); // contain
    const auto place = [&](const TimelineEdge& e, bool end) {
        using Range = TimelineEdge::Range;
        double a = view ? enter : 0.0, b = view ? leave : max;
        if (view) switch (e.range) {
        case Range::Contain: a = inner, b = outer; break;
        case Range::Entry: b = inner; break;
        case Range::Exit: a = outer; break;
        case Range::EntryCrossing: b = start + extent - far; break;
        case Range::ExitCrossing: a = start - near; break;
        default: break;
        }
        return e.range == Range::Normal ? end ? b : a : a + length(e.at, b - a);
    };
    const double from = place(AnimationTimelines::at(all.starts, r.index), false), to = place(AnimationTimelines::at(all.ends, r.index), true);
    line.progress = to > from ? (now - from) / (to - from) : now < from ? -1.0 : 2.0;
    line.at_end = now >= max && std::fabs(line.progress - 1.0) < 1e-6;
    line.state = State::Moves;
}

// Puts the current values of all animations of a part into its style; later ones win.
void Page::sample_animations(AnimatedPart& part, ComputedStyle& st, float root_font, const MediaEnv& env) const {
    reset_animated(st, part.base, part.fields);
    part.fields = {};
    std::erase_if(part.running, [&](const RunningAnimation& r) { return r.script && !_script_animations.count(r.script); });
    for (RunningAnimation& r : part.running) {
        r.shown = moment_of(part, r);
        if (!r.shown.in_effect || (r.change && r.change->place != JsEngine::EffectChange::Place::Own)) continue;
        if (!part.fields) {
            apply_keyframes(st, r.effect, part.base, r.shown.progress, root_font, env);
        } else {
            const ComputedStyle below = st;
            apply_keyframes(st, r.effect, below, r.shown.progress, root_font, env);
        }
        part.fields |= r.effect.fields;
    }
}

Page::StyleScope Page::style_scope(const Document* doc) {
    if (doc == _doc.get()) return {_doc.get(), &_styles, &_author_sheets, &_style_rule_cache, _layout.get(), media_env(), 0};
    for (auto& [id, st] : _iframes)
        if (st.doc_keepalive && st.doc_keepalive.get() == doc)
            return {st.doc_keepalive.get(), &st.styles, &st.sheets, &st.rule_cache, st.layout.get(),
                    frame_env(st, id), id};
    return {};
}

// Hands the current values of custom properties to the next restyle; true if there are others now
bool Page::note_custom_values(const Node* n, size_t part_index, AnimatedPart& part, const StyleScope& at, float root_font) {
    Document::CustomValues now;
    auto& all = at.doc->animated_custom;
    const auto known = all.find(n);
    for (const RunningAnimation& r : part.running) {
        if (!r.shown.in_effect || (r.change && r.change->place != JsEngine::EffectChange::Place::Own)) continue;
        for (const KeyframeEffect::Custom& c : r.effect.customs) {
            const auto named = [&](const auto& v) { return v.first == c.name; };
            auto own = std::find_if(part.own.begin(), part.own.end(), named);
            if (own == part.own.end()) {
                const std::string* v = part.base.custom_props ? part.base.custom_props->lookup(c.name) : nullptr;
                own = part.own.insert(own, {c.name, v ? *v : std::string()});
            }
            const auto before = std::find_if(now.begin(), now.end(), named); // of the animation below
            std::string value = custom_value(r.effect, c, before != now.end() ? before->second : own->second, r.shown.progress, part.base, root_font, at.env);
            if (before != now.end()) before->second = std::move(value);
            else now.emplace_back(c.name, std::move(value));
        }
    }
    if (now == (known != all.end() ? known->second[part_index] : Document::CustomValues{})) return false;
    all[n][part_index] = std::move(now);
    return true;
}

float Page::root_font_size(const StyleScope& at) {
    const Node* html = at.doc ? at.doc->document_element() : nullptr;
    const auto it = html ? at.styles->find(html) : at.styles->end();
    return it != at.styles->end() ? it->second.root_size() : 16.0f;
}

void Page::stop_animations(const Node* n) {
    const auto it = _animations.find(n);
    if (it == _animations.end()) return;
    if (n->owner_doc) n->owner_doc->animated_custom.erase(n);
    for (size_t part = 0; part < std::size(it->second.parts); ++part)
        if (it->second.parts[part])
            for (const RunningAnimation& r : it->second.parts[part]->running) {
                note_animation_event(n, part, r, "animationcancel", r.shown.elapsed, _anim_time_sec);
                note_style_animation_end(n, r.number, true);
            }
    _animations.erase(it);
}

// For scripts the pseudo-elements of a view transition belong to the document element
static Node* element_of(const Node* n) { return n->is_transition_part() ? n->owner_doc->document_element() : const_cast<Node*>(n); }
static std::string pseudo_of(const Node* n, size_t part) {
    if (!n->is_transition_part()) return part_name(part);
    if (n == n->owner_doc->transition_root()) return n->tag;
    const std::string_view name = n->attr("name");
    return n->tag + "(" + (name.starts_with(TransitionName::kMadeUp) ? std::string(TransitionName::kMatchElement) : serialize_identifier(name)) + ")";
}

void Page::note_animation_event(const Node* n, size_t part, const RunningAnimation& r, const char* type, double elapsed, double due) {
    if (r.script || is_part_of_control(part) || (type == std::string_view("animationcancel") && r.told != AnimationMoment::Phase::Active)) return;
    _animation_events.push_back({NodeRef(element_of(n)), type, r.name, elapsed, due, pseudo_of(n, part)});
}

// CSS Scoping 3.3: a name is looked up in the tree of the rule that has it and then in those around it. Blink
// also finds those of the shadow tree of the element.
const KeyframesRule* Page::find_keyframes(const Node* n, const std::string& name, uint32_t tree, KeyframesOfTrees& trees, const StyleScope& at) const {
    const auto in_tree = [&](const Node* host) -> const KeyframesRule* { // null for the document
        const auto [it, fresh] = trees.try_emplace(host);
        const auto note = [&](const Stylesheet& sheet) { for (const KeyframesRule& rule : sheet.keyframes) it->second[rule.name] = &rule; }; // the last one counts
        if (fresh && host) for (const Stylesheet* sheet : shadow_tree_sheets(*at.doc, host, at.env)) note(*sheet);
        else if (fresh) {
            if (at.doc->transition_root()) {
                note(default_ua_stylesheet(at.doc->quirks));
                if (at.doc->transition->sheet) note(*at.doc->transition->sheet);
            }
            for (const Stylesheet& sheet : *at.sheets) note(sheet);
        }
        const auto rule = it->second.find(name);
        return rule == it->second.end() ? nullptr : rule->second;
    };
    const auto host_of = [](const Node* of) {
        while (of->parent) of = of->parent;
        return of->shadow_host;
    };
    const Node* host = tree == AnimationStyle::kTreeOfElement ? host_of(n) : tree == n->id ? n : tree ? at.doc->find_by_node_id(tree) : nullptr;
    const KeyframesRule* found = in_tree(host);
    while (!found && host) found = in_tree(host = host_of(host));
    if (!found && n->shadow_root) found = in_tree(n);
    return found;
}

// Inside of the outermost <svg>, and not in a <foreignObject>
bool Page::is_svg_part(const Node* n, const StyleMap& styles) {
    const auto inside = [&](const Node* e) {
        const auto it = e ? styles.find(e) : styles.end();
        return it != styles.end() && it->second.in_svg;
    };
    return (inside(n) || n->tag == "foreignobject") && inside(n->parent);
}

// Hands the values that animations and transitions give an element to the painting of the picture
void Page::note_svg_values(const Node* n, const StyleMap& styles) {
    FieldSet fields;
    if (const auto it = _animations.find(n); it != _animations.end() && it->second.parts[kElement]) fields = it->second.parts[kElement]->fields;
    if (const auto it = _transitions.find(n); it != _transitions.end()) for (const auto& t : it->second.parts[kElement]) fields |= FieldSet::of(t.first);
    const auto sit = styles.find(n);
    if (!fields || sit == styles.end() || !is_svg_part(n, styles)) {
        if (n->svg_shown && n->owner_doc) n->owner_doc->svg_changed(n);
        n->svg_shown.reset();
        _svg_shown.erase(n);
        return;
    }
    if (n->owner_doc) n->owner_doc->svg_changed(n);
    if (!n->svg_shown) n->svg_shown = std::make_unique<std::vector<std::pair<std::string, std::string>>>();
    n->svg_shown->clear();
    svg_field_values(sit->second, fields, *n->svg_shown);
    _svg_shown.insert(n);
}

// The picture around a changed element is to be drawn again, and those that refer to it. False if that takes a layout.
bool Page::mark_svg(const Node* n) {
    const Node* svg = outer_svg(n);
    if (!_layout || !svg) return false;
    if (!_svg_users) _svg_users = std::make_unique<SvgUsers>(svg_users(*_layout, _fonts));
    if (_svg_users->masks.count(svg)) return false;
    if (const LayoutBox* box = _layout->find_box(svg); box && !box->children.empty()) return false; // the layout places a <foreignObject>
    _marked_svgs.insert(svg);
    if (const auto it = _svg_users->by_svg.find(svg); it != _svg_users->by_svg.end()) _marked_svgs.insert(it->second.begin(), it->second.end());
    return true;
}

// On the screen or less than one further
bool Page::is_near_view(const Node* n) const {
    Rect r;
    if (!_layout || !_layout->screen_rect(n, r)) return false;
    const float w = static_cast<float>(_layout_w), h = static_cast<float>(_layout_h);
    float sx = _scroll_x, sy = _scroll_y;
    scrolled_by(*_layout, _styles, n, sx, sy);
    return r.x + r.w > sx - w && r.x < sx + 2.0f * w && r.y + r.h > sy - h && r.y < sy + 2.0f * h;
}

// Draws those near the view. The others wait for it, and for the end of the animations.
bool Page::draw_marked_svgs() {
    if (_marked_svgs.empty() || !_layout || _layout_node_died || _doc->dirty_layout) return false;
    const bool running = _has_active_animations || !_transitions.empty();
    bool drawn = false;
    for (auto it = _marked_svgs.begin(); it != _marked_svgs.end();) {
        auto* box = const_cast<LayoutBox*>(_layout->find_box(*it));
        const bool near = box && is_near_view(*it);
        if (box && !near && running) {
            ++it;
            continue;
        }
        if (const auto now = _styles.find(*it); box && now != _styles.end() && box->style->custom_props != now->second.custom_props) box->style.edit().custom_props = now->second.custom_props;
        if (box) draw_svg_box(*box, _fonts, !near ? SvgDrawing::Later : running ? SvgDrawing::Once : SvgDrawing::Now);
        drawn |= box != nullptr;
        it = _marked_svgs.erase(it);
    }
    return drawn;
}

// Starts, keeps or stops the animations of an element after a restyle and shows their values.
// Returns whether something changed that its children inherit.
bool Page::update_animations_of(const Node* n, ComputedStyle& st, KeyframesOfTrees& keyframes, Recolored& recolored, const StyleScope& at) {
    const auto scripted = _script_animated.find(n);
    if (!wants_animation(st) && scripted == _script_animated.end()) {
        stop_animations(n);
        return false;
    }
    const float root_font = root_font_size(at);
    AnimatedElement& e = _animations[n];
    e.depth = 0;
    for (const Node* p = parent_of(n); p; p = parent_of(p)) ++e.depth;
    const Node* parent = parent_of(n);
    const auto pit = parent ? at.styles->find(parent) : at.styles->end();
    ComputedStyle before = st;

    for (size_t i = 0; i < std::size(e.parts); ++i) {
        if (i == kElement + 1 && inherited_values_differ(before, st)) { // the parts inherit what is shown
            follow_parts(n, st, at, false);
            for (size_t k = i; k < kStyleParts; ++k) if (const ComputedStyle* const s = part_style(st, k)) set_part_style(before, k, std::make_shared<ComputedStyle>(*s));
        }
        std::unique_ptr<AnimatedPart>& part = e.parts[i];
        const ComputedStyle* base = part_style(before, i);
        std::vector<RunningAnimation> old;
        if (part) old = std::move(part->running);
        std::vector<uint64_t> scripts;
        if (base && scripted != _script_animated.end())
            for (const uint64_t id : scripted->second)
                if (_script_animations.find(id)->second.pseudo == part_name(i)) scripts.push_back(id);
        if (base && (base->animation || !scripts.empty())) {
            if (!part) part = std::make_unique<AnimatedPart>();
            part->base = *base;
            part->running.clear();
            part->fields = {};
            static const AnimationStyle none;
            const AnimationStyle& a = base->animation ? *base->animation.p : none;
            const ComputedStyle* above = i != kElement ? &before : pit != at.styles->end() ? &pit->second : nullptr;
            for (size_t k = 0; k < a.names.size(); ++k) {
                const KeyframesRule* rule = a.names[k].empty() ? nullptr : find_keyframes(n, a.names[k], a.tree, keyframes, at);
                if (!rule) continue;
                const bool paused = AnimationStyle::at(a.paused, k, false);
                RunningAnimation r;
                const auto same = std::find_if(old.begin(), old.end(), [&](const RunningAnimation& o) { return o.name == a.names[k]; });
                if (same != old.end()) {
                    r = std::move(*same);
                    old.erase(same);
                    if (r.paused != paused) {
                        r.time = _anim_time_sec - r.time; // from the start to the time that passed, or back
                        r.fresh |= !r.own_state;
                        if (r.clock && !r.own_state && !r.clock->canceled()) { // the time of a script, the state of the style
                            const double at = r.clock->current(_timeline_ms);
                            r.clock->hold = paused ? at : std::nan("");
                            r.clock->start = paused || r.clock->rate == 0.0 ? std::nan("") : _timeline_ms - at / r.clock->rate;
                        }
                    }
                } else {
                    r.name = a.names[k];
                    r.time = paused ? 0.0 : _anim_time_sec;
                }
                r.paused = paused;
                r.index = k;
                const AnimationTimelines* lines = a.timelines.p.get();
                const bool driven = lines && AnimationTimelines::at(lines->uses, k).kind != TimelineUse::Kind::Auto;
                if (driven != (r.line.state != RunningAnimation::Line::State::Time)) r.line.state = driven ? RunningAnimation::Line::State::Waiting : RunningAnimation::Line::State::Time;
                r.line.owner = {};
                r.line.looked = 0;
                TimingFunction even;
                even.kind = TimingFunction::Kind::Linear;
                const bool other = r.change && r.change->keyframes;
                r.effect = make_keyframe_effect(other ? *r.change->keyframes : *rule, other ? even : AnimationStyle::at(a.timings, k, TimingFunction{}),
                                                other ? AnimationComposition::Replace : AnimationStyle::at(a.compositions, k, AnimationComposition::Replace), *base, above, root_font, at.env);
                if (r.change) r.own_times = changed_times(a, k, even, *r.change);
                part->running.push_back(std::move(r));
            }
            for (const uint64_t id : scripts) {
                RunningAnimation r;
                r.script = id;
                TimingFunction even;
                even.kind = TimingFunction::Kind::Linear;
                r.effect = make_keyframe_effect(*_script_animations.find(id)->second.keyframes, even, AnimationComposition::Replace, *base, above, root_font, at.env);
                part->running.push_back(std::move(r));
            }
        } else {
            part.reset();
        }
        for (const RunningAnimation& r : old) {
            note_animation_event(n, i, r, "animationcancel", r.shown.elapsed, _anim_time_sec);
            note_style_animation_end(n, r.number, true);
        }
        if (!part) continue;
        for (RunningAnimation& r : part->running) {
            for (KeyframeEffect::Custom& c : r.effect.customs) {
                for (const Stylesheet& sheet : *at.sheets)
                    for (const PropertyRule& p : sheet.properties)
                        if (p.name == c.name) { c.typed = trim_view(p.syntax) != "*"; c.whole = trim_view(p.syntax) == "<integer>"; }
            }
        }
        if (i == kElement) {
            sample_animations(*part, st, root_font, at.env);
        } else {
            auto ps = std::make_shared<ComputedStyle>(*base);
            sample_animations(*part, *ps, root_font, at.env);
            set_part_style(st, i, std::move(ps));
        }
    }
    const CssColor color = st.color;
    st.color = before.color;
    set_animated_color(n, color, recolored, *at.styles);
    return inherited_values_differ(before, st);
}

// Brings the animations in line with the new styles of the given subtrees. Lists the elements whose children have to be styled again.
std::vector<Node*> Page::update_animations(const std::vector<Restyled>& roots, Recolored& recolored, const StyleScope& at, std::vector<Node*>& own) {
    KeyframesOfTrees keyframes;
    std::vector<Node*> again;
    std::vector<Restyled> trees = roots;
    if (Node* const tree = at.doc->transition_root())
        if (std::any_of(roots.begin(), roots.end(), [&](const Restyled& r) { return r.below && (r.node == at.doc->root.get() || r.node == tree->parent); })) trees.push_back({tree, true});
    for (const Restyled& root : trees) {
        walk_nodes(root.node, true, [&](Node* n) {
            if (!n->is_element()) return root.below;
            const auto it = at.styles->find(n);
            if (it == at.styles->end() || it->second.display == Display::None) stop_animations(n);
            else if (is_animated(n, &it->second)) {
                if (update_animations_of(n, at.styles->edit(n), keyframes, recolored, at)) again.push_back(n);
                const auto e = _animations.find(n);
                bool other = false;
                for (size_t i = 0; e != _animations.end() && i < std::size(e->second.parts); ++i)
                    if (AnimatedPart* part = e->second.parts[i].get()) other |= note_custom_values(n, i, *part, at, root_font_size(at));
                if (other) own.push_back(n);
            }
            return root.below;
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
void Page::note_animation_progress(const Node* n, size_t part_index, const AnimatedPart& part, RunningAnimation& r) {
    if (r.script) return;
    using Phase = AnimationMoment::Phase;
    const auto [a, index] = times_of(part, r);
    const double duration = a.duration_at(index), iterations = AnimationStyle::at(a.iterations, index, 1.0f);
    const double total = duration > 0.0 && iterations > 0.0 ? duration * iterations : 0.0;
    const AnimationMoment& m = r.shown;
    const double delay = AnimationStyle::at(a.delays, index, 0.0f), start = _anim_time_sec - m.elapsed; // of the active time
    if (r.told == Phase::Before && m.phase != Phase::Before) {
        const double skipped = std::min(std::max(0.0, -delay), total);
        note_animation_event(n, part_index, r, "animationstart", skipped, start + skipped);
    }
    if (m.phase == Phase::After && r.told != Phase::After) note_style_animation_end(n, r.number, false);
    if (m.phase == Phase::After && r.told != Phase::After) note_animation_event(n, part_index, r, "animationend", total, start + total);
    else if (m.phase == Phase::Active && r.told == Phase::Active && m.iteration != r.told_iteration)
        note_animation_event(n, part_index, r, "animationiteration", m.iteration * duration, start + m.iteration * duration);
    r.told = m.phase;
    r.told_iteration = m.iteration;
}

// Shows new opacity and transforms without layout. Boxes that are only translated are moved by move_animated_boxes().
bool Page::show_effects(LayoutBox* box, const ComputedStyle& old, const ComputedStyle& st, std::vector<BoxMove>& moves) {
    if (!box || box->inline_fragment || box->next_part || !same_transform(box->style, old)) return false;
    if (!same_transform(old, st)) {
        const Rect& r = box->border_box;
        if (!box->style->has_any_transform() || !st.has_any_transform()) return false; // it contains fixed boxes, or not
        const Mat4 to = st.transform_matrix(r.x, r.y, r.w, r.h);
        const bool slides = ComputedStyle::is_pure_translation(to);
        // Steps of 1/64 px, which floats add without an error that grows from frame to frame
        const float dx = std::round(((slides ? static_cast<float>(to.m[0][3]) : 0.0f) - box->moved_x) * 64.0f) / 64.0f;
        const float dy = std::round(((slides ? static_cast<float>(to.m[1][3]) : 0.0f) - box->moved_y) * 64.0f) / 64.0f;
        if (dx != 0.0f || dy != 0.0f) {
            if (box->is_sticky) return false;
            moves.push_back({box, dx, dy});
        }
    }
    copy_effects(box->style.edit(), st);
    return true;
}

// Takes a box with new insets to its place without a layout, if that is all that they change
bool Page::show_insets(const Node* n, const ComputedStyle& st, std::vector<BoxMove>& moves) const {
    LayoutBox* box = _layout ? const_cast<LayoutBox*>(_layout->find_box(n)) : nullptr;
    if (!box || box->node != n || !moves_by_insets(*box, st)) return false;
    moves.push_back({box, 0.0f, 0.0f, true});
    return true;
}

void Page::move_animated_boxes(const std::vector<BoxMove>& moves) {
    if (moves.empty()) return;
    for (const BoxMove& m : moves) {
        if (!m.placed) continue;
        const ComputedStyle& st = _styles.find(m.box->node)->second;
        ComputedStyle& own = m.box->style.edit();
        own.left = st.left;
        own.right = st.right;
        own.top = st.top;
        own.bottom = st.bottom;
    }
    move_boxes(moves);
    if (compares_layouts() && !_layout->truncated && std::all_of(moves.begin(), moves.end(), [](const BoxMove& m) { return m.placed; }))
        if (const auto whole = compute_layout(*_doc, _styles, _fonts, _images, _layout_w, _layout_h, nullptr, true)) note_difference(*whole, *_layout);
    _content_w = std::max(_layout->border_box.w, _layout->scroll_w);
    _content_h = std::max(_layout->border_box.h, _layout->scroll_h);
    _layout_notified = false; // observers and regions that scroll go by the new places
    _js.layout_changed();
}

// "Update the rendering" ends with new styles, also in the frames of the loading that nobody sees: what they take away has no events
void Page::end_unseen_frame() {
    std::vector<Node*> roots;
    if (!_doc || !_has_active_animations) return;
    for (const Node* n : _animated_nodes)
        if (Document* const doc = _animations.count(n) ? n->owner_doc : nullptr; doc && doc->root && doc->needs_style_recompute() && std::find(roots.begin(), roots.end(), doc->root.get()) == roots.end()) roots.push_back(doc->root.get());
    for (Node* root : roots) {
        if (root != _doc->root.get()) flush_iframe_layout_if_dirty(root, true);
        else recompute_styles();
    }
    if (!roots.empty()) _doc->dirty_paint = true;
}

// HTML "update the rendering": what the scripts of a frame see belongs to one moment of the page clock
void Page::begin_frame(double at_ms) {
    if (at_ms <= _timeline_ms) return;
    const double step = std::min(_load_ms, at_ms - _timeline_ms);
    _load_ms -= step;
    if (step > 0.0) end_unseen_frame();
    tick_css_animations(static_cast<float>(step * 0.001), at_ms);
    tick_css_transitions();
    send_animation_events();
}

// A page at rest has no frames: the next task does not see the time of the last one
void Page::catch_up_timeline() {
    if (_has_active_animations || !_transitions.empty()) return;
    if (const double now = _js.page_time_ms(); now > _timeline_ms + 1000.0 / 60.0) _timeline_ms = now;
}

static bool has_lines(const ComputedStyle& st) { return st.underline || st.line_through || st.overline; }

Page::AnimationTick& Page::tick_of(std::vector<AnimationTick>& ticks, const Document* doc) {
    for (AnimationTick& t : ticks) if (t.at.doc == doc) return t;
    AnimationTick t;
    t.at = style_scope(doc);
    t.at.doc = const_cast<Document*>(doc);
    if (t.at.styles) t.root_font = root_font_size(t.at);
    t.in_place = t.at.layout && !doc->dirty_layout && (t.at.frame || !_layout_node_died);
    return ticks.emplace_back(std::move(t));
}

void Page::show_animated_svg(AnimationTick& t, const Node* n, const ComputedStyle& old, const ComputedStyle& st) {
    if (st == old) return;
    note_svg_values(n, *t.at.styles);
    t.svg_changed = true;
    if (!t.in_place || t.at.frame || !mark_svg(n)) t.moved.push_back(n);
    if (inherited_values_differ(old, st) || old.color != st.color) restyle_children(n);
}

// The previous ones are in _old_effects
void Page::show_animated_effects(AnimationTick& t, const Node* n, const ComputedStyle& st) {
    if (st.opacity == _old_effects.opacity && same_transform(st, _old_effects)) return;
    t.changed = true;
    if (!t.in_place || !show_effects(const_cast<LayoutBox*>(t.at.layout->find_box(n)), _old_effects, st, t.moves)) t.moved.push_back(n);
}

void Page::note_placed(EffectWatch& watch, const Node* n, const ComputedStyle& old, const ComputedStyle& st) {
    if (!_on_gpu) return;
    if (!same_place(old, st)) watch.placed(n->id, LayoutBox::NotGenerated);
    const auto part = [&](const auto& before, const auto& now, LayoutBox::Generated which) {
        if (before && now && before != now && !same_place(*before, *now)) watch.placed(n->id, which);
    };
    part(old.before_style, st.before_style, LayoutBox::Before);
    part(old.after_style, st.after_style, LayoutBox::After);
}

void Page::show_animated(AnimationTick& t, const Node* n, const ComputedStyle& old, ComputedStyle& st) {
    if (st == old) return;
    note_placed(t.at.frame ? _iframes.find(t.at.frame)->second.watch : _effect_watch, n, old, st);
    t.changed = true;
    const CssColor color = st.color;
    st.color = old.color;
    if (!t.in_place || t.at.frame || !show_animated_style(n, old, t.repaint, t.moves)) {
        t.moved.push_back(n);
        t.lines |= has_lines(old) || has_lines(st);
    }
    set_animated_color(n, color, t.recolored, *t.at.styles);
    if (inherited_values_differ(old, st)) restyle_children(n);
}

// What only the box of a pseudo-element shows needs no layout
bool Page::show_part(LayoutBox* box, const ComputedStyle& old, const ComputedStyle& st, std::vector<BoxMove>& moves) {
    if (!box || box->inline_fragment || box->next_part) return false;
    ComputedStyle rest = old;
    copy_effects(rest, st);
    rest.background = st.background;
    // Its text has copies of the other paint values
    const bool empty = st.content.empty() && !st.content_parts && rest.bg == st.bg && rest.mask == st.mask && rest.border_image == st.border_image && !rest.refers_to_svg() && !st.refers_to_svg();
    const StyleChange change = compare_styles(rest, st);
    if (change == StyleChange::Layout || (change == StyleChange::Paint && !empty) || !show_effects(box, old, st, moves)) return false;
    ComputedStyle& own = box->style.edit();
    if (change == StyleChange::Paint) copy_paint_style(own, st);
    own.background = st.background;
    return true;
}

void Page::show_animated_part(AnimationTick& t, const Node* n, size_t part, ComputedStyle& st, std::shared_ptr<ComputedStyle> next) {
    const ComputedStyle old = *part_style(st, part);
    if (*next == old) return;
    const bool after = part == kAfter, generated = after || part == kBefore;
    if (_on_gpu && generated && !same_place(old, *next)) (t.at.frame ? _iframes.find(t.at.frame)->second.watch : _effect_watch).placed(n->id, after ? LayoutBox::After : LayoutBox::Before);
    t.changed = true;
    if (!t.in_place || !generated || !show_part(const_cast<LayoutBox*>(t.at.layout->find_generated(n, after)), old, *next, t.moves)) t.moved.push_back(n);
    set_part_style(st, part, std::move(next));
}

// Has the next layout make these boxes anew, also those that were to be changed in place
void Page::mark_moved(const AnimationTick& t) {
    Document& doc = *t.at.doc;
    if (t.lines) doc.dirty_layout = true;
    for (const auto* list : {&t.moved, &t.repaint}) for (const Node* n : *list) doc.mark_layout_dirty(n, true);
    for (const auto& [n, c] : t.recolored) doc.mark_layout_dirty(n, true);
    for (const BoxMove& m : t.moves) if (m.box->node) doc.mark_layout_dirty(m.box->node, true);
}

bool Page::finish_ticks(std::vector<AnimationTick>& ticks) {
    bool any = false;
    for (AnimationTick& t : ticks) {
        any |= t.restyled;
        if (t.at.frame) {
            if (!t.changed && !t.svg_changed) continue;
            const auto it = _iframes.find(t.at.frame);
            it->second.animated |= !t.at.doc->dirty_layout && !t.at.doc->dirty_paint && !t.at.doc->needs_style_recompute();
            if (!t.moved.empty()) mark_moved(t);
            else if (!t.moves.empty()) move_boxes(t.moves);
            t.at.doc->dirty_paint = any = true;
            continue;
        }
        if (t.moved.empty() ? draw_marked_svgs() : t.svg_changed) t.changed = true;
        if (!t.changed) continue;
        if (!t.moved.empty() || !repaint_in_place(t.repaint) || !recolor_boxes(t.recolored)) mark_moved(t);
        else move_animated_boxes(t.moves);
        _doc->dirty_paint = any = true;
    }
    return any;
}

bool Page::tick_css_animations(float dt_sec, double at_ms) {
    _anim_time_sec += dt_sec;
    _timeline_ms = at_ms;
    if (!_doc || (!_has_active_animations && !_scroll_driven)) return false;
    bool running = false;
    _scroll_driven = false;
    std::vector<AnimationTick> ticks;
    std::vector<std::pair<const Node*, size_t>> custom; // parts where a custom property may have another value
    for (const Node* n : _animated_nodes) {
        const auto it = _animations.find(n);
        if (it == _animations.end()) continue;
        AnimationTick& tick = tick_of(ticks, n->owner_doc);
        if (!tick.at.styles) continue;
        const auto sit = tick.at.styles->find(n);
        if (sit == tick.at.styles->end()) continue;
        ComputedStyle& st = tick.at.styles->edit(n);
        for (size_t i = 0; i < std::size(it->second.parts); ++i) {
            AnimatedPart* part = it->second.parts[i].get();
            const ComputedStyle* shown = part_style(st, i);
            if (!part || !shown) continue;
            bool moved = false;
            for (RunningAnimation& r : part->running) {
                if (r.script && !_script_animations.count(r.script)) { // the next restyle takes it out
                    moved = true;
                    continue;
                }
                if (r.line.state != RunningAnimation::Line::State::Time) {
                    _scroll_driven = true;
                    follow_scroller(n, *part, r, tick.at);
                }
                const AnimationMoment m = moment_of(*part, r);
                r.fresh = false;
                running |= !r.script && r.line.state == RunningAnimation::Line::State::Time && (r.clock ? std::isnan(r.clock->hold) && !r.clock->canceled() : !r.paused) && (m.phase != AnimationMoment::Phase::After || (r.clock && r.clock->rate < 0.0));
                moved |= m.in_effect != r.shown.in_effect || m.phase != r.shown.phase || m.iteration != r.shown.iteration || (m.in_effect && m.progress != r.shown.progress);
            }
            FieldSet fields = part->fields;
            for (const RunningAnimation& r : part->running) fields |= r.effect.fields;
            if (moved && std::any_of(part->running.begin(), part->running.end(), [](const RunningAnimation& r) { return !r.effect.customs.empty(); })) custom.emplace_back(n, i);
            const auto sample = [&](ComputedStyle& to) { sample_animations(*part, to, tick.root_font, tick.at.env); };
            if (moved && i == kElement && is_svg_part(n, *tick.at.styles)) {
                const ComputedStyle old = st;
                sample(st);
                show_animated_svg(tick, n, old, st);
            } else if (moved && i == kElement && are_effects(fields)) {
                copy_effects(_old_effects, st);
                sample(st);
                show_animated_effects(tick, n, st);
            } else if (moved && i == kElement) {
                const ComputedStyle old = st;
                sample(st);
                if (inherited_values_differ(old, st)) follow_parts(n, st, tick.at, true);
                show_animated(tick, n, old, st);
            } else if (moved) {
                auto next = std::make_shared<ComputedStyle>(*shown);
                sample(*next);
                show_animated_part(tick, n, i, st, std::move(next));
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
    for (const auto& [n, i] : custom) {
        AnimationTick& tick = tick_of(ticks, n->owner_doc);
        if (!note_custom_values(n, i, *_animations.find(n)->second.parts[i], tick.at, tick.root_font)) continue;
        n->owner_doc->mark_style_dirty(const_cast<Node*>(n), false);
        tick.restyled = true;
    }
    return finish_ticks(ticks);
}

// By the time when they were due, then in tree order; a transition runs a frame before it starts
void Page::send_animation_events() {
    for (const uint64_t id : std::exchange(_script_ends, {}))
        if (const auto it = _script_animations.find(id); it != _script_animations.end() && it->second.told && it->second.node) _js.script_animation_ended(it->second.node.get(), id);
    tell_animation_ends();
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
        if (ev->node) _js.dispatch_animation_event(ev->node.get(), ev->type, ev->name, ev->elapsed, ev->pseudo);
}

// Loading lets time go by with the frames that scripts ask for, and one at the end
void Page::pass_load_time(double ms, int64_t budget_ms) {
    _load_ms = ms;
    _js.tick_timers(ms, budget_ms);
    const double left = std::exchange(_load_ms, 0.0);
    end_unseen_frame();
    tick_css_animations(static_cast<float>(left * 0.001), std::max(_timeline_ms, _js.page_time_ms()));
    tick_css_transitions();
    send_animation_events();
    step_in_document();
}

void Page::note_transition_event(const Node* n, size_t part, size_t field, const char* type, double elapsed, double due) {
    if (!is_part_of_control(part)) _animation_events.push_back({NodeRef(element_of(n)), type, std::string(field_name(field)), elapsed, due, pseudo_of(n, part)});
}

void Page::cancel_transition(const Node* n, size_t part, size_t field, const RunningTransition& t) {
    if (t.told_run) note_transition_event(n, part, field, "transitioncancel", std::clamp(passed_of(t), 0.0, t.duration), _anim_time_sec);
    note_style_animation_end(n, t.number, true);
}

bool Page::is_in_transition(const Node* n, size_t part, std::string_view property) const {
    const auto it = _transitions.find(n);
    if (it == _transitions.end() || it->second.parts[part].empty()) return false;
    const PartTransitions& running = it->second.parts[part];
    const FieldSet fields = transition_fields(property, *running.begin()->second.to);
    return std::any_of(running.begin(), running.end(), [&](const auto& t) { return fields.has(t.first); });
}

// Each side with the size of its own font
static std::shared_ptr<const ComputedStyle> with_lengths_in_px(const ComputedStyle& s) {
    auto own = std::make_shared<ComputedStyle>(s);
    font_lengths_in_px(*own);
    return own;
}

// Starts, keeps, turns or ends the transitions of an element and its parts after a restyle (CSS Transitions 1, 3)
void Page::update_transitions_of(const Node* n, const ComputedStyle& before, OldStyles& shown_before, Recolored& recolored,
                                    std::vector<const Node*>& inheriting, const StyleScope& at) {
    const auto sit = at.styles->find(n);
    ElementTransitions running;
    if (const auto it = _transitions.find(n); it != _transitions.end()) {
        running = std::move(it->second);
        _transitions.erase(it);
    }
    const bool gone = sit == at.styles->end() || sit->second.display == Display::None;
    const bool moves = sit != at.styles->end() && before.display != Display::None && (!gone || stays_shown(sit->second));
    std::shared_ptr<const ComputedStyle> after;
    for (size_t part = 0; part < kStyleParts; ++part) {
        const ComputedStyle *const was = part_style(before, part), *const now = moves ? part_style(sit->second, part) : nullptr;
        if (now && was && was->display != Display::None && (now->display != Display::None || stays_shown(*now))) {
            if (running.parts[part].empty() && !now->transition) continue;
            const std::shared_ptr<const ComputedStyle> goal = with_lengths_in_px(*now);
            if (part == kElement) after = goal;
            turn_transitions(n, part, *was, goal, running.parts[part], at);
            continue;
        }
        for (const auto& [field, t] : running.parts[part]) cancel_transition(n, part, field, t);
        running.parts[part].clear();
    }
    if (running.empty()) return;
    if (at.layout) shown_before.emplace(n, before);
    ComputedStyle& st = at.styles->edit(n);
    const float root_font = root_font_size(at);
    const bool own = !running.parts[kElement].empty();
    if (own) show_transitions(st, running.parts[kElement], root_font, at.env);
    for (size_t part = 1; part < kStyleParts; ++part) {
        if (running.parts[part].empty()) continue;
        auto shown = std::make_shared<ComputedStyle>(*part_style(st, part));
        show_transitions(*shown, running.parts[part], root_font, at.env);
        set_part_style(st, part, std::move(shown));
    }
    _transitions[n] = std::move(running);
    if (!own) return;
    const bool inherits = inherited_values_differ(*after, st);
    if (inherits) follow_parts(n, st, at, false);
    const CssColor color = st.color;
    st.color = after->color;
    set_animated_color(n, color, recolored, *at.styles);
    if (gone && st.display != Display::None) n->not_shown = false; // what is inside gets its styles again
    if (gone ? st.display != Display::None : inherits) inheriting.push_back(n);
}

void Page::turn_transitions(const Node* n, size_t part, const ComputedStyle& before, const std::shared_ptr<const ComputedStyle>& after, PartTransitions& running, const StyleScope& at) {
    const std::shared_ptr<const ComputedStyle> from = with_lengths_in_px(before);
    static const TransitionStyle none;
    const TransitionStyle& list = after->transition.p ? *after->transition.p : none;
    std::vector<FieldSet> covers; // by the items of the list
    for (const std::string& p : list.properties) covers.push_back(transition_fields(p, *after));
    if (list.properties.empty()) covers.push_back(transition_fields("all", *after));

    const float root_font = root_font_size(at);
    const FieldSet differing = differing_fields(*from, *after);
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
        const bool starts = differing.has(field) && t.duration + delay > 0.0 &&
                            (mix_fields(probe, *from, *after, bit, 0.5f, root_font, at.env) || (item > 0 && AnimationStyle::at(list.discrete, item - 1, false)));
        if (starts && was_running && !differing_fields(*old->second.from, *after).has(field)) {
            // Back to where it came from: only as long as it was on the way
            const RunningTransition& o = old->second;
            const double way = o.duration > 0.0 ? o.timing.at(static_cast<float>(std::clamp(passed_of(o) / o.duration, 0.0, 1.0))) : 1.0;
            t.shortened = std::clamp(std::fabs(way * o.shortened + 1.0 - o.shortened), 0.0, 1.0);
            t.duration *= t.shortened;
            if (delay < 0.0) delay *= t.shortened;
        }
        if (was_running) {
            cancel_transition(n, part, field, old->second);
            running.erase(old);
        }
        if (!starts) continue;
        t.from = from;
        t.to = after;
        t.start = _anim_time_sec + delay;
        t.delay = delay;
        t.skipped = std::clamp(-delay, 0.0, t.duration);
        running.emplace(field, std::move(t));
    }
}

AnimationMoment Page::moment_of(const RunningTransition& t) const {
    const double passed = passed_of(t);
    if (t.change) {
        AnimationMoment m = animation_moment(*t.own_times, 0, passed, t.clock && t.clock->rate < 0.0, t.change->first_iteration);
        m.progress = t.own_times->timings[0].at(m.progress);
        return m;
    }
    AnimationMoment m;
    m.in_effect = passed < t.duration;
    m.phase = passed < 0.0 ? AnimationMoment::Phase::Before : m.in_effect ? AnimationMoment::Phase::Active : AnimationMoment::Phase::After;
    m.progress = passed < 0.0 ? 0.0f : m.in_effect ? t.timing.at(static_cast<float>(passed / t.duration)) : 1.0f;
    return m;
}

void Page::show_transitions(ComputedStyle& st, const PartTransitions& running, float root_font, const MediaEnv& env) const {
    for (const auto& [field, t] : running) {
        const bool own = !(t.clock && t.clock->canceled()) && (!t.change || t.change->place == JsEngine::EffectChange::Place::Own);
        const AnimationMoment m = own ? moment_of(t) : AnimationMoment{};
        mix_fields(st, *t.from, *t.to, FieldSet::of(field), m.in_effect ? m.progress : 1.0f, root_font, env);
    }
}

// The parts of an element where what they inherit from it moves. `animated`: with their animations, which would else start anew
void Page::follow_parts(const Node* n, ComputedStyle& st, const StyleScope& at, bool animated) {
    bool any = false;
    for (size_t part = 1; part < kStyleParts; ++part) any |= part_style(st, part) != nullptr;
    if (!any) return;
    const float root_font = root_font_size(at);
    const ComputedStyle now = compute_parts(*at.doc, n, *at.sheets, at.env, *at.styles, st, root_font, at.rules);
    const auto running = _transitions.find(n);
    const auto animations = _animations.find(n);
    for (size_t part = 1; part < kStyleParts; ++part) {
        const ComputedStyle *const shown = part_style(st, part), *const made = part_style(now, part);
        if (!shown || !made) continue;
        auto next = std::make_shared<ComputedStyle>(*made);
        next->has_content = shown->has_content;
        next->content = shown->content;
        next->content_parts = shown->content_parts;
        next->counted_content = shown->counted_content;
        if (running != _transitions.end()) show_transitions(*next, running->second.parts[part], root_font, at.env);
        if (AnimatedPart* const a = animated && animations != _animations.end() ? animations->second.parts[part].get() : nullptr) {
            a->base = *next;
            sample_animations(*a, *next, root_font, at.env);
        }
        set_part_style(st, part, std::move(next));
    }
}

bool Page::tick_css_transitions() {
    if (!_doc || _transitions.empty()) return false;
    std::vector<AnimationTick> ticks;
    for (auto it = _transitions.begin(); it != _transitions.end();) {
        const Node* n = it->first;
        AnimationTick& tick = tick_of(ticks, n->owner_doc);
        const auto sit = tick.at.styles ? tick.at.styles->find(n) : StyleMap::iterator{};
        if (!tick.at.styles || sit == tick.at.styles->end()) {
            it = _transitions.erase(it);
            continue;
        }
        ComputedStyle& st = tick.at.styles->edit(n);
        const PartTransitions& own = it->second.parts[kElement];
        FieldSet fields;
        for (const auto& entry : own) fields |= FieldSet::of(entry.first);
        const bool svg_part = is_svg_part(n, *tick.at.styles);
        const auto show = [&] { show_transitions(st, own, tick.root_font, tick.at.env); };
        if (own.empty()) {
        } else if (svg_part) {
            const ComputedStyle old = st;
            show();
            show_animated_svg(tick, n, old, st);
        } else if (are_effects(fields)) {
            copy_effects(_old_effects, st);
            show();
            show_animated_effects(tick, n, st);
        } else {
            const ComputedStyle old = st;
            show();
            if (inherited_values_differ(old, st)) follow_parts(n, st, tick.at, true);
            show_animated(tick, n, old, st);
        }
        for (size_t part = 0; part < kStyleParts; ++part) {
            PartTransitions& running = it->second.parts[part];
            if (const ComputedStyle* const shown = part && !running.empty() ? part_style(st, part) : nullptr) {
                auto next = std::make_shared<ComputedStyle>(*shown);
                show_transitions(*next, running, tick.root_font, tick.at.env);
                show_animated_part(tick, n, part, st, std::move(next));
            }
            for (auto entry = running.begin(); entry != running.end();) {
                RunningTransition& t = entry->second;
                if (!t.told_run) note_transition_event(n, part, entry->first, "transitionrun", t.skipped, t.start - t.delay);
                t.told_run = true;
                if (!t.told && passed_of(t) >= 0.0) {
                    note_transition_event(n, part, entry->first, "transitionstart", std::max(0.0, t.skipped), t.start + std::max(0.0, t.skipped));
                    t.told = true;
                }
                const bool nowhere = t.change && t.change->place == JsEngine::EffectChange::Place::Nowhere;
                const bool ended = passed_of(t) >= t.duration || nowhere;
                if (ended && t.own_times && !nowhere && moment_of(t).in_effect) { // it goes on to show its end
                    if (!t.told_end) {
                        note_style_animation_end(n, t.number, false);
                        note_transition_event(n, part, entry->first, "transitionend", t.duration, t.start + t.duration);
                    }
                    t.told_end = true;
                    ++entry;
                    continue;
                }
                if (ended) note_style_animation_end(n, t.number, false);
                if (ended) note_transition_event(n, part, entry->first, "transitionend", t.duration, t.start + t.duration);
                if (ended && part == kElement && t.to->display == Display::None && t.from->display != Display::None && field_name(entry->first) == "display") n->owner_doc->note_dirty_subtree(const_cast<Node*>(n)); // gone now
                entry = ended ? running.erase(entry) : std::next(entry);
            }
        }
        it = it->second.empty() ? _transitions.erase(it) : std::next(it);
        if (svg_part) note_svg_values(n, *tick.at.styles);
    }
    return finish_ticks(ticks);
}

// For the objects that script has of them
void Page::tell_animation_ends() {
    for (const StyleAnimationEnd& e : std::exchange(_style_ends, {})) if (e.node) _js.script_animation_ended(e.node.get(), e.number, e.canceled);
}

void Page::stop_transitions(const Node* n) {
    const auto it = _transitions.find(n);
    if (it == _transitions.end()) return;
    for (size_t part = 0; part < kStyleParts; ++part)
        for (const auto& [field, t] : it->second.parts[part]) cancel_transition(n, part, field, t);
    _transitions.erase(it);
}

// What leaves the document ends its transitions and animations, also when it comes back at once
void Page::stop_removed() {
    std::vector<const Node*> gone;
    for (const auto& t : _transitions) if (t.first->left_page) gone.push_back(t.first);
    for (const Node* n : gone) stop_transitions(n);
    gone.clear();
    for (const auto& a : _animations) if (a.first->left_page) gone.push_back(a.first);
    for (const Node* n : gone) stop_animations(n);
}

void Page::note_style_animation_end(const Node* n, uint64_t number, bool canceled) {
    if (number) _style_ends.push_back({NodeRef(element_of(n)), number, canceled});
}

// The transitions and animations that styles started, for getAnimations()
void Page::list_style_animations(Node& root, bool subtree, std::vector<JsEngine::StyleAnimation>& out) {
    if (root.owner_doc == _doc.get()) flush_layout();
    else flush_iframe_layout_if_dirty(&root);
    stop_removed();
    tell_animation_ends();
    std::vector<Node*> nodes;
    // The same tree only: a shadow root has a getAnimations() of its own
    if (!subtree) nodes.push_back(&root);
    else if (_transitions.size() + _animations.size() > 0) {
        const auto add = [&](Node* n) { if (n->connected && (_transitions.count(n) || _animations.count(n))) nodes.push_back(n); };
        walk_nodes(&root, false, add);
        if (Node* const tree = root.owner_doc->transition_root(); tree && (&root == root.owner_doc->root.get() || root.is_document_element())) walk_nodes(tree, true, add);
    }
    const auto known = [&](uint64_t& number) { return number ? number : number = ++_script_animation_id; };
    for (Node* n : nodes) {
        const auto it = _transitions.find(n);
        if (it == _transitions.end()) continue;
        for (size_t part = 0; part < (subtree ? kStyleParts : 1); ++part) {
            if (is_part_of_control(part)) continue;
            for (auto& [field, t] : it->second.parts[part]) {
                if (passed_of(t) >= t.duration && !(t.own_times && moment_of(t).in_effect)) continue; // over
                if (t.change && t.change->place != JsEngine::EffectChange::Place::Own) continue; // script has it
                JsEngine::StyleAnimation& a = out.emplace_back();
                a.number = known(t.number);
                a.target = element_of(n);
                a.pseudo = pseudo_of(n, part);
                a.name = field_name(field);
                a.easing = t.timing.str();
                a.transition = true;
                a.paused = t.clock && !std::isnan(t.clock->hold);
                a.pending = !t.told_run && (!t.clock || std::isnan(t.clock->start));
                a.duration = t.duration * 1000.0;
                a.delay = t.delay * 1000.0;
                a.current = (passed_of(t) + t.delay) * 1000.0;
                a.fill = AnimationFill::Backwards;
                for (const ComputedStyle* st : {t.from.get(), t.to.get()}) {
                    std::vector<std::pair<std::string, std::string>> value;
                    field_values(*st, FieldSet::of(field), value);
                    a.frames.push_back({st == t.to.get() ? 1.0 : 0.0, "linear", "auto", std::move(value)});
                }
            }
        }
    }
    for (Node* n : nodes) {
        const auto it = _animations.find(n);
        if (it == _animations.end()) continue;
        const StyleScope at = style_scope(n->owner_doc);
        for (size_t i = 0; i < (subtree ? std::size(it->second.parts) : 1); ++i) {
            AnimatedPart* part = it->second.parts[i].get();
            if (!part || !at.sheets || is_part_of_control(i)) continue;
            for (RunningAnimation& r : part->running) {
                if (r.script || (r.clock && r.clock->canceled()) || (r.change && r.change->place != JsEngine::EffectChange::Place::Own)) continue;
                const auto [s, index] = times_of(*part, r);
                const double delay = AnimationStyle::at(s.delays, index, 0.0);
                const AnimationMoment now = moment_of(*part, r);
                JsEngine::StyleAnimation a;
                a.fill = AnimationStyle::at(s.fills, index, AnimationFill::None);
                if (now.phase == AnimationMoment::Phase::After && !now.in_effect) continue; // over
                a.number = known(r.number);
                a.target = element_of(n);
                a.pseudo = pseudo_of(n, i);
                a.name = r.name;
                a.easing = "linear"; // that of the style holds from one keyframe to the next
                a.paused = r.own_state ? !std::isnan(r.clock->hold) : r.paused;
                a.pending = r.fresh;
                a.duration = s.duration_at(index) * 1000.0;
                a.delay = delay * 1000.0;
                a.iterations = AnimationStyle::at(s.iterations, index, 1.0f);
                a.direction = AnimationStyle::at(s.directions, index, AnimationDirection::Normal);
                a.current = r.clock ? r.clock->current(_timeline_ms) : (r.paused ? r.time : _anim_time_sec - r.time) * 1000.0;
                for (KeyframeText& k : keyframe_texts(r.effect, part->base)) a.frames.push_back({k.offset, std::move(k.easing), std::move(k.composite), std::move(k.values)});
                out.push_back(std::move(a));
            }
        }
    }
}

void Page::steer_style_animation(uint64_t number, const JsEngine::AnimationClock& clock, bool state) {
    _has_active_animations = true;
    for (auto& [n, e] : _animations) {
        for (const auto& part : e.parts) {
            if (!part) continue;
            for (RunningAnimation& r : part->running) {
                if (r.number != number) continue;
                r.clock = clock;
                r.own_state |= state;
                r.fresh &= std::isnan(clock.start); // a start time ends the waiting
                if (n->owner_doc) n->owner_doc->mark_style_dirty(const_cast<Node*>(n), false);
                return;
            }
        }
    }
    const FoundTransition f = find_transition(number);
    if (!f.node) return;
    RunningTransition& t = f.running->find(f.field)->second;
    t.clock = clock;
    show_changed(f);
    if (!clock.canceled()) return;
    if (t.told_run) note_transition_event(f.node, f.part, f.field, "transitioncancel", 0.0, _anim_time_sec);
    f.running->erase(f.field);
    if (const auto it = _transitions.find(f.node); it->second.empty()) _transitions.erase(it);
}

Page::FoundTransition Page::find_transition(uint64_t number) {
    for (auto& [n, e] : _transitions)
        for (size_t part = 0; part < kStyleParts; ++part)
            for (const auto& [field, t] : e.parts[part]) if (t.number == number) return {n, part, &e.parts[part], field};
    return {};
}

void Page::show_changed(const FoundTransition& f) {
    const Node* const n = f.node;
    const StyleScope at = style_scope(n->owner_doc);
    if (!at.styles || at.styles->find(n) == at.styles->end()) return;
    ComputedStyle& own = at.styles->edit(n);
    if (!part_style(own, f.part)) return;
    const ComputedStyle old = own;
    const auto next = f.part ? std::make_shared<ComputedStyle>(*part_style(own, f.part)) : nullptr;
    show_transitions(f.part ? *next : own, *f.running, root_font_size(at), at.env);
    if (f.part) set_part_style(own, f.part, next);
    if (!f.part && inherited_values_differ(old, own)) {
        follow_parts(n, own, at, true);
        restyle_children(n);
    }
    if (has_lines(old) || has_lines(own)) n->owner_doc->dirty_layout = true;
    n->owner_doc->mark_layout_dirty(n, true);
}

// updateTiming() and the like: what the style says counts only for the rest (CSS Animations 2, 4)
bool Page::change_style_animation(uint64_t number, JsEngine::EffectChange&& change) {
    _has_active_animations = true;
    for (auto& [n, e] : _animations) {
        for (const auto& part : e.parts) {
            if (!part) continue;
            for (RunningAnimation& r : part->running) {
                if (r.script || r.number != number) continue;
                if (!change.keyframes && r.change) change.keyframes = r.change->keyframes;
                r.change = std::make_shared<const JsEngine::EffectChange>(std::move(change));
                if (n->owner_doc) n->owner_doc->mark_style_dirty(const_cast<Node*>(n), false);
                return true;
            }
        }
    }
    const FoundTransition f = find_transition(number);
    if (!f.node) return false;
    RunningTransition& t = f.running->find(f.field)->second;
    if (!t.styled) {
        AnimationStyle as;
        as.durations = {t.duration};
        as.delays = {t.delay};
        as.fills = {AnimationFill::Backwards};
        t.styled = std::make_shared<const AnimationStyle>(std::move(as));
    }
    t.change = std::make_shared<const JsEngine::EffectChange>(std::move(change));
    t.own_times = changed_times(*t.styled, 0, t.timing, *t.change);
    const double begin = t.start - t.delay, iterations = t.own_times->iterations[0];
    t.delay = t.own_times->delays[0];
    t.start = begin + t.delay;
    t.duration = iterations > 0.0 ? t.own_times->duration_at(0) * iterations : 0.0;
    t.skipped = std::clamp(-t.delay, 0.0, t.duration);
    show_changed(f);
    return true;
}

// Where the transitions of what was not shown start
void Page::take_starting_styles(StartingStyles& starting, OldStyles& before, const StyleMap& styles) {
    for (auto& [n, from] : starting.of) {
        if (from.element) {
            before.insert_or_assign(n, std::move(from.style));
            continue;
        }
        const auto [it, fresh] = before.try_emplace(n);
        if (fresh) it->second = styles.find(n)->second; // nothing else of it changed
        for (size_t part = 1; part < kStyleParts; ++part)
            if (const ComputedStyle* const s = part_style(from.style, part)) set_part_style(it->second, part, std::make_shared<ComputedStyle>(*s));
    }
}

// Starts and ends transitions and animations after a restyle, and styles again what inherits their values
bool Page::settle_animations(const StyleScope& at, const OldStyles& before, OldStyles& shown_before, std::vector<Restyled>& roots, bool all, Recolored& recolored) {
    bool again = false;
    const auto restyle = [&](const auto& parents, std::vector<Restyled>& restyled) {
        at.doc->dirty_style = false;
        for (const Node* n : parents) restyle_children(n);
        update_styles(*at.doc, *at.sheets, at.env, *at.styles, at.rules, &restyled);
        again = true;
    };
    std::vector<const Node*> inheriting; // parents whose children have to follow
    for (const auto& [n, old_style] : before) update_transitions_of(n, old_style, shown_before, recolored, inheriting, at);
    if (!inheriting.empty()) {
        std::vector<Restyled> more;
        restyle(inheriting, more);
        roots.insert(roots.end(), more.begin(), more.end());
    }
    // Animations; what children inherit from them takes another pass over the children
    std::vector<Restyled> restyled = roots;
    while (!restyled.empty()) {
        std::vector<Node*> own;
        const std::vector<Node*> parents = update_animations(restyled, recolored, at, own);
        if ((parents.empty() && own.empty()) || (all && restyled != roots)) break;
        for (Node* n : own) at.doc->note_dirty_subtree(n);
        restyle(parents, restyled);
        all = !restyled.empty() && restyled.front().node == at.doc->root.get();
    }
    const auto here = [&](const Node* n) { return n->owner_doc == at.doc; };
    for (const Node* n : std::vector<const Node*>(_svg_shown.begin(), _svg_shown.end())) if (here(n)) note_svg_values(n, *at.styles);
    for (const Node* n : _animated_nodes) if (here(n)) note_svg_values(n, *at.styles);
    for (const auto& t : _transitions) if (here(t.first)) note_svg_values(t.first, *at.styles);
    return again;
}

// The styles of a frame, in whole or where something changed
void Page::restyle_frame(Document& doc, IframeState& st, const MediaEnv& env, bool fresh) {
    OldStyles before, shown_before;
    StartingStyles starting;
    const auto snap = [&](const Node* n, const ComputedStyle& shown) { before.emplace(n, unanimated_style(n, shown)); };
    std::vector<Restyled> roots;
    const bool sheets_came = std::exchange(st.sheets_came, false);
    doc.dirty_style.sheets_done();
    stop_removed();
    if (!st.styles.empty() && !doc.needs_style_recompute()) return;
    if (!st.styles.empty() && !doc.dirty_style && doc.has_subtree_dirty_style) {
        update_styles(doc, st.sheets, env, st.styles, &st.rule_cache, &roots, [&](const Node* n, const ComputedStyle* old_style, const ComputedStyle* new_style) {
            if (new_style && !doc.resources_dirty && wants_images(n, old_style, *new_style, st.images, st.attempted_images)) doc.resources_dirty = true;
            if (old_style && new_style) note_placed(st.watch, n, *old_style, *new_style);
            const bool fades = new_style && has_transitions(*new_style) && !fresh && !(sheets_came && old_style && !has_transitions(*old_style)); // as in the page
            if (old_style && !n->left_page && (fades || _transitions.count(n))) snap(n, *old_style);
        }, &starting);
    } else {
        for (const auto& [n, ps] : st.styles) if (!n->left_page && (has_transitions(ps) || _transitions.count(n))) snap(n, ps);
        starting.before = &st.styles;
        st.styles = compute_styles(doc, st.sheets, env, &st.rule_cache, &starting);
        doc.resources_dirty = true;
        roots.push_back({doc.root.get(), true});
    }
    take_starting_styles(starting, before, st.styles);
    Recolored recolored; // the layout that follows takes the colors from the styles
    settle_animations(style_scope(&doc), before, shown_before, roots, roots.size() == 1 && roots[0].node == doc.root.get(), recolored);
    doc.dirty_style = doc.has_subtree_dirty_style = false;
}

void Page::restyle_children(const Node* n) {
    auto mark = [&](const Node* parent) {
        for (const auto& ch : parent->children) {
            if (!ch->is_element()) continue;
            n->owner_doc->note_dirty_subtree(ch.get());
        }
    };
    mark(n);
    if (n->shadow_root) mark(n->shadow_root.get());
    if (Node* const tree = n->is_document_element() ? n->owner_doc->transition_root() : nullptr) n->owner_doc->note_dirty_subtree(tree);
}

} // namespace brwsr
