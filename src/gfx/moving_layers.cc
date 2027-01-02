// Divides what a page paints into the layers that move in their own way when it scrolls
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gfx/moving_layers.h"

#include "gfx/display_index.h"
#include "gfx/svg_filter.h"

namespace brwsr {

namespace {

struct MoveParams : LayerParams {
    StickyRange y;
    bool fixed = false;
    OwnKind own = OwnKind::None;
};

bool is_push(DrawOp op) { return op == DrawOp::PushClip || op == DrawOp::PushTransform || op == DrawOp::PushLayer || op == DrawOp::PushMove; }
bool is_pop(DrawOp op) { return op == DrawOp::PopClip || op == DrawOp::PopTransform || op == DrawOp::PopLayer || op == DrawOp::PopMove; }

DrawOp pop_of(DrawOp push) {
    return push == DrawOp::PushClip ? DrawOp::PopClip : push == DrawOp::PushTransform ? DrawOp::PopTransform : DrawOp::PopLayer;
}

// How something moves: with the page, or like a fixed or sticky box
struct Motion {
    StickyRange y;
    bool fixed = false;
    OwnKind own = OwnKind::None; // like what is around it, in a layer of its own
    bool has_clip = false; // by what moves with the page around a sticky box
    Rect clip;

    bool operator==(const Motion&) const = default;
    bool sticky() const { return !fixed && y.sticks(); }
};

// Transform and clip in effect, in the coordinates of the motion
struct State {
    Planar to;
    bool   moved = false, has_clip = false;
    Rect   clip;

    Rect map(const Rect& r) const { return moved ? to.bounds(r) : r; }
    Rect visible(const Rect& r) const { return has_clip ? rect_intersect(map(r), clip) : map(r); }
    void enter(const DrawCmd& c) {
        if (c.op == DrawOp::PushTransform) {
            to = moved ? to * c.transform : c.transform;
            moved = true;
        } else if (c.op == DrawOp::PushClip) {
            clip = visible(c.rect);
            has_clip = true;
        }
    }
};

struct Scope {
    size_t  id = 0; // place of its push command
    DrawCmd push;
    State   before;
};

struct Part {
    Motion motion;
    std::vector<DrawCmd> cmds;
    std::vector<size_t>  open;     // ids of the scopes that are open at the end of cmds
    std::vector<DrawOp>  closing;  // and what closes them
    std::vector<Rect>    ink;      // covers all of cmds

    void paints(const Rect& r) {
        constexpr size_t kMany = 32;
        if (!ink.empty()) {
            const Rect both = rect_union(ink.back(), r);
            if (both.w * both.h <= ink.back().w * ink.back().h + r.w * r.h) { ink.back() = both; return; }
        }
        ink.push_back(r);
        if (ink.size() < kMany) return;
        for (size_t i = 0; i < kMany / 2; ++i) ink[i] = rect_union(ink[2 * i], ink[2 * i + 1]);
        ink.resize(kMany / 2);
    }
    void close_to(size_t depth) {
        while (open.size() > depth) {
            DrawCmd pop;
            pop.op = closing.back();
            cmds.push_back(std::move(pop));
            open.pop_back();
            closing.pop_back();
        }
    }
};

// Where `r` can be on the page while it scrolls, for what is not fixed
Rect reach(const Motion& m, Rect r) {
    if (!m.sticky()) return r;
    const float up = m.y.far < StickyRange::kNone ? std::max(0.0f, m.y.orig - m.y.min) : 0.0f;
    const float down = m.y.near > -StickyRange::kNone ? std::max(0.0f, m.y.max - m.y.orig) : 0.0f;
    r.y -= up;
    r.h += up + down;
    return m.has_clip ? rect_intersect(r, m.clip) : r;
}

class Splitter {
public:
    Splitter(std::vector<DrawCmd> cmds, float scroll) : _in(std::move(cmds)), _scroll(scroll) { _parts.emplace_back(); }

    void run() {
        for (_at = 0; _at < _in.size(); ++_at) {
            DrawCmd& c = _in[_at];
            if (c.op == DrawOp::PushMove) enter_move(static_cast<const MoveParams&>(*c.layer));
            else if (c.op == DrawOp::PopMove) leave_move();
            else if (c.op == DrawOp::PushLayer && c.layer->covers_group() && _groups && _outer.empty()) cover_group();
            else if (is_push(c.op)) {
                _scopes.push_back({_at, std::move(c), _state});
                _state.enter(_scopes.back().push);
                if (_scopes.back().push.op == DrawOp::PushLayer && !_groups++) _piece = kNone;
            } else if (is_pop(c.op)) {
                if (_scopes.empty()) continue;
                _groups -= _scopes.back().push.op == DrawOp::PushLayer;
                _state = _scopes.back().before;
                _scopes.pop_back();
            } else paint(c);
        }
        for (Part& p : _parts) p.close_to(0);
    }

    void give(DisplayList& out) {
        out.cmds = std::move(_parts.front().cmds);
        for (size_t i = 1; i < _parts.size(); ++i) {
            MovingLayer l;
            l.y = _parts[i].motion.y;
            l.fixed = _parts[i].motion.fixed;
            l.own = _parts[i].motion.own;
            l.has_clip = _parts[i].motion.has_clip;
            l.clip_rect = _parts[i].motion.clip;
            l.cmds = std::move(_parts[i].cmds);
            out.layers.push_back(std::move(l));
        }
    }

private:
    static constexpr size_t kNone = static_cast<size_t>(-1);
    static constexpr size_t kMaxParts = 32; // with more, the boxes that only change stay in the page

    struct Outer {
        Motion motion;
        State  state;
        std::vector<Scope> scopes;
    };

    void enter_move(const MoveParams& m) {
        Outer outer{_motion, _state, _scopes};
        _outer.push_back(std::move(outer));
        if (m.own != OwnKind::None && _groups) return; // what has effects is one picture
        _piece = kNone;
        if (m.own != OwnKind::None) { // the clips and transforms around it stay
            if (_parts.size() < kMaxParts) _motion.own = std::max(_motion.own, m.own);
            return;
        }
        _motion = {m.y, m.fixed, OwnKind::None, !m.fixed && _state.has_clip, !m.fixed && _state.has_clip ? _state.clip : Rect{}};
        // The effects of what is around apply; its clips stay where they are, and no transform is around a fixed box
        std::erase_if(_scopes, [&](const Scope& s) { return s.push.op == DrawOp::PushClip || (m.fixed && s.push.op == DrawOp::PushTransform); });
        _state.has_clip = false;
        if (m.fixed) _state = {};
        for (Scope& s : _scopes) s.before.has_clip = false;
    }

    void leave_move() {
        if (_outer.empty()) return;
        if (_motion != _outer.back().motion) _piece = kNone;
        _motion = _outer.back().motion;
        _state = _outer.back().state;
        _scopes = std::move(_outer.back().scopes);
        _outer.pop_back();
        _piece = kNone;
    }

    // A mask covers each piece that its group has been divided into
    void cover_group() {
        size_t end = _at, depth = 0;
        for (; end < _in.size(); ++end) {
            if (is_push(_in[end].op)) ++depth;
            else if (is_pop(_in[end].op) && --depth == 0) break;
        }
        if (end == _in.size()) return;
        const size_t group = std::find_if(_scopes.rbegin(), _scopes.rend(), [](const Scope& s) { return s.push.op == DrawOp::PushLayer; })->id;
        for (Part& p : _parts) {
            const auto it = std::find(p.open.begin(), p.open.end(), group);
            if (it == p.open.end() || p.motion != _motion) continue;
            p.close_to(static_cast<size_t>(it - p.open.begin()) + 1);
            p.cmds.insert(p.cmds.end(), _in.begin() + static_cast<ptrdiff_t>(_at), _in.begin() + static_cast<ptrdiff_t>(end) + 1);
        }
        _at = end;
    }

    void paint(DrawCmd& c) {
        size_t k = 0;
        if (_parts.size() > 1 || _motion != Motion{}) {
            if (_groups) { // all of a group goes to one place, up to the next box that moves
                if (_piece == kNone) {
                    const Rect r = ink_ahead();
                    if (r.empty()) return;
                    _piece = place(r);
                }
                k = _piece;
            } else {
                const Rect r = _state.visible(ink(c));
                if (r.empty()) return;
                k = place(r);
            }
        }
        Part& p = _parts[k];
        size_t same = 0;
        while (same < p.open.size() && same < _scopes.size() && p.open[same] == _scopes[same].id) ++same;
        p.close_to(same);
        for (size_t i = same; i < _scopes.size(); ++i) {
            p.cmds.push_back(_scopes[i].push);
            p.open.push_back(_scopes[i].id);
            p.closing.push_back(pop_of(_scopes[i].push.op));
        }
        p.cmds.push_back(std::move(c));
    }

    static Rect ink(const DrawCmd& c) {
        Rect r = cmd_ink_bounds(c);
        if (c.op == DrawOp::Backdrop && !r.empty()) {
            const float more = 3.0f * c.blur;
            r = {r.x - more, r.y - more, r.w + 2.0f * more, r.h + 2.0f * more};
        }
        return r;
    }

    // What the open group still paints before the next box that moves
    Rect ink_ahead() const {
        float more = 0.0f;
        const auto grow = [&](const DrawCmd& c) {
            if (c.op != DrawOp::PushLayer) return;
            for (const FilterOp& f : c.layer->filters)
                if (f.svg) more += f.svg->reach;
                else
                if (f.kind == FilterOp::Kind::Blur || f.kind == FilterOp::Kind::DropShadow) more += 3.0f * f.amount + std::max(std::fabs(f.dx), std::fabs(f.dy));
        };
        size_t depth = 0; // of the scopes around the group and in it
        for (const Scope& s : _scopes) grow(s.push);
        while (_scopes[depth].push.op != DrawOp::PushLayer) ++depth;
        State now = _state;
        std::vector<State> before;
        for (const Scope& s : _scopes) before.push_back(s.before);
        Rect all;
        for (size_t i = _at; i < _in.size() && before.size() > depth; ++i) {
            const DrawCmd& c = _in[i];
            if (c.op == DrawOp::PushMove || c.op == DrawOp::PopMove) break;
            if (is_push(c.op)) {
                before.push_back(now);
                now.enter(c);
                grow(c);
            } else if (is_pop(c.op)) {
                now = before.back();
                before.pop_back();
            } else all = rect_union(all, now.visible(ink(c)));
        }
        return all.empty() ? all : Rect{all.x - more, all.y - more, all.w + 2.0f * more, all.h + 2.0f * more};
    }

    bool meet(const Part& p, const Rect& r) const {
        for (const Rect& o : p.ink) {
            if (p.motion.fixed == _motion.fixed) {
                if (!rect_intersect(reach(p.motion, o), reach(_motion, r)).empty()) return true;
                continue;
            }
            const Rect still = _motion.fixed ? r : o, moving = _motion.fixed ? reach(p.motion, o) : reach(_motion, r);
            if (still.x < moving.x + moving.w && moving.x < still.x + still.w && moving.y + moving.h > still.y && moving.y - _scroll < still.y + still.h) return true;
        }
        return false;
    }

    // The lowest place that is above all that `r` can cover
    size_t place(const Rect& r) {
        size_t to = kNone;
        for (size_t k = _parts.size(); k-- > 0;) {
            if (_parts[k].motion == _motion) to = k;
            if (meet(_parts[k], r)) break;
        }
        if (to == kNone) {
            to = _parts.size();
            _parts.emplace_back().motion = _motion;
        }
        if (to) _parts[to].paints(r);
        return to;
    }

    std::vector<DrawCmd> _in;
    float  _scroll; // no page scrolls further
    size_t _at = 0;
    Motion _motion;
    State  _state;
    std::vector<Scope> _scopes;
    std::vector<Outer> _outer;
    size_t _groups = 0;     // effects around the current command
    size_t _piece = kNone;  // where the current piece of a group goes
    std::vector<Part> _parts; // the page, and what is above it
};

} // namespace

DrawCmd push_move_cmd(bool fixed, const StickyRange& y) {
    auto params = std::make_shared<MoveParams>();
    params->fixed = fixed;
    params->y = y;
    DrawCmd cmd = DisplayList::push_layer_cmd(std::move(params));
    cmd.op = DrawOp::PushMove;
    return cmd;
}

DrawCmd push_own_cmd(OwnKind kind) {
    auto params = std::make_shared<MoveParams>();
    params->own = kind;
    DrawCmd cmd = DisplayList::push_layer_cmd(std::move(params));
    cmd.op = DrawOp::PushMove;
    return cmd;
}

DrawCmd pop_move_cmd() {
    DrawCmd cmd;
    cmd.op = DrawOp::PopMove;
    return cmd;
}

void flatten_layers(DisplayList& list, float scroll, float w, float h) {
    std::vector<DrawCmd> out;
    const Rect window{0.0f, 0.0f, w, h};
    if (!list.clear_color.transparent()) DisplayList::fill_rect_into(out, window, list.clear_color);
    const auto add = [&](std::vector<DrawCmd>& cmds, float shift) {
        float to[6] = {1.0f, 0.0f, 0.0f, 1.0f, 0.0f, shift};
        if (shift != 0.0f) DisplayList::push_transform_into(out, to, {0.0f, -shift, w, h});
        size_t groups = 0;
        for (DrawCmd& c : cmds) {
            if (c.op == DrawOp::PushTransform || c.op == DrawOp::PushLayer) ++groups;
            else if (c.op == DrawOp::PopTransform || c.op == DrawOp::PopLayer) groups -= groups > 0;
            else if (c.op == DrawOp::PopClip && !out.empty() && out.back().op == DrawOp::PushClip) {
                out.pop_back();
                continue;
            } else if (!groups && !is_push(c.op) && !is_pop(c.op)) {
                const Rect r = cmd_ink_bounds(c);
                if (rect_intersect({r.x, r.y + shift, r.w, r.h}, window).empty()) continue;
            }
            out.push_back(std::move(c));
        }
        if (shift != 0.0f) DisplayList::pop_transform_into(out);
    };
    add(list.cmds, -scroll);
    for (MovingLayer& l : list.layers) {
        if (l.has_clip) DisplayList::push_clip_into(out, {l.clip_rect.x, l.clip_rect.y - scroll, l.clip_rect.w, l.clip_rect.h}, 0.0f);
        if (l.own != OwnKind::None) out.push_back(push_own_cmd(l.own));
        add(l.cmds, l.shift(scroll));
        if (l.own != OwnKind::None) out.push_back(pop_move_cmd());
        if (l.has_clip) DisplayList::pop_clip_into(out);
    }
    list.cmds = std::move(out);
    list.layers.clear();
    list.clear_color = Color::clear();
    list.content_height = h;
}

void split_moving_layers(std::vector<DrawCmd> cmds, DisplayList& out) {
    out.layers.clear();
    if (std::none_of(cmds.begin(), cmds.end(), [](const DrawCmd& c) { return c.op == DrawOp::PushMove; })) {
        out.cmds = std::move(cmds);
        return;
    }
    Splitter s(std::move(cmds), out.content_height);
    s.run();
    s.give(out);
}

} // namespace brwsr
