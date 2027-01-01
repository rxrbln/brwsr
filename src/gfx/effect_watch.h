// Which boxes change their effects, place or size while the page is shown, by animations or scripts
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "gfx/matrix.h"
#include "gfx/paint.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <unordered_map>

namespace brwsr {

// A box whose transform, opacity, filters, place or size changed twice in a short time is drawn in a layer of its own until it rests.
class EffectWatch {
public:
    void tick(float seconds) { _now += static_cast<double>(seconds); }
    // True once when boxes have come to rest that the last paint kept in layers, so that they go back into the page
    bool rested() {
        if (_now < _rest_at) return false;
        _rest_at = kNever;
        return true;
    }
    bool waits() const { return _rest_at != kNever; }

    // Left, margins, sizes or the like of a box have another value than in the last paint
    void placed(uint64_t node, LayoutBox::Generated part) {
        Seen& s = _seen.try_emplace(key(node, part)).first->second;
        s.paint = _paint;
        s.placed = _now;
        count(s, _paint + 1);
        s.moved = _now;
    }

    double used() const { return _used; } // of `area`, by the last paint

    // For one call of build_display_list(). `area` is what all textures may take, and `most` what one does, in px of the page.
    OwnLayer start(double area, double most) {
        std::erase_if(_seen, [this](const auto& s) { return s.second.paint != _paint; }); // gone since the last one
        ++_paint;
        _rest_at = kNever;
        _area = area;
        _used = 0.0;
        _most = most;
        const bool places = std::any_of(_seen.begin(), _seen.end(), [this](const auto& s) { return _now - s.second.placed < kRest; });
        return {[this](const LayoutBox& box) { return changes(box); }, places};
    }

private:
    static constexpr double kNever = std::numeric_limits<double>::infinity();
    static constexpr double kRest = 0.25; // seconds
    struct Seen {
        Mat4       to;
        float      opacity = 1.0f;
        FilterList filters, backdrop;
        double     changed = -kNever, moved = -kNever, scaled = -kNever, placed = -kNever;
        bool       again = false; // not only once
        uint64_t   paint = 0, counted = 0;
    };

    static uint64_t key(uint64_t node, LayoutBox::Generated part) { return node * 4u + part; }

    // Once for each paint, however much changes in it
    void count(Seen& s, uint64_t paint) const {
        if (s.counted == paint) return;
        s.counted = paint;
        s.again = _now - s.changed < kRest;
        s.changed = _now;
    }

    static bool set(FilterList& to, const std::shared_ptr<const FilterList>& now) {
        static const FilterList none;
        const FilterList& l = now ? *now : none;
        if (to == l) return false;
        to = l;
        return true;
    }

    OwnKind changes(const LayoutBox& box) {
        if (!box.node || box.generated == LayoutBox::OtherPseudo) return OwnKind::None;
        const ComputedStyle& st = *box.style;
        const bool effects = st.opacity < 1.0f || st.filters || st.backdrop_filters, looks = effects || st.has_any_transform();
        auto it = _seen.find(key(box.node->id, box.generated));
        if (!looks && (it == _seen.end() || _now - it->second.placed >= kRest)) return OwnKind::None;
        const bool fresh = it == _seen.end();
        if (fresh) it = _seen.try_emplace(key(box.node->id, box.generated)).first;
        Seen& s = it->second;
        const Mat4 to = st.has_any_transform() ? st.transform_matrix(0.0f, 0.0f, box.border_box.w, box.border_box.h) : Mat4();
        bool other = set(s.filters, st.filters), moves = false, scales = false;
        other |= set(s.backdrop, st.backdrop_filters);
        other |= s.opacity != st.opacity;
        for (int r = 0; r < 4; ++r) {
            for (int c = 0; c < 4; ++c) {
                const bool differs = s.to.m[r][c] != to.m[r][c];
                moves |= differs;
                scales |= differs && (c < 3 || r == 3);
            }
        }
        s.opacity = st.opacity;
        s.to = to;
        s.paint = _paint;
        if (fresh || other || moves) { // what has just got effects may have begun to change
            count(s, _paint);
            if (moves) s.moved = _now;
            if (scales) s.scaled = _now;
        }
        if (!s.again || _now - s.changed >= kRest) return OwnKind::None;
        if (effects) {
            const double px = std::min(_most, static_cast<double>(box.border_box.w) * static_cast<double>(box.border_box.h));
            if (px > _area) return OwnKind::None;
            _area -= px;
            _used += px;
        }
        _rest_at = std::min(_rest_at, s.changed + kRest);
        return _now - s.scaled < kRest ? OwnKind::Scales : _now - s.moved < kRest ? OwnKind::Moves : OwnKind::Plain;
    }

    std::unordered_map<uint64_t, Seen> _seen;
    uint64_t _paint = 0;
    double   _now = 0.0, _rest_at = kNever, _area = 0.0, _most = 0.0, _used = 0.0;
};

} // namespace brwsr
