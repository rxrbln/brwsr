// Which boxes change their effects while the page is shown, by animations or scripts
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

// A box whose transform, opacity or filters changed twice in a short time is drawn in a layer of its own until it rests.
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

    // For one call of build_display_list(). `area` is what all textures may take, and `most` what one does, in px of the page.
    OwnLayer start(double area, double most) {
        std::erase_if(_seen, [this](const auto& s) { return s.second.paint != _paint; }); // gone since the last one
        ++_paint;
        _rest_at = kNever;
        _area = area;
        _most = most;
        return [this](const LayoutBox& box) { return changes(box); };
    }

private:
    static constexpr double kNever = std::numeric_limits<double>::infinity();
    static constexpr double kRest = 0.25; // seconds
    struct Seen {
        Mat4       to;
        float      opacity = 1.0f;
        FilterList filters, backdrop;
        double     changed = -kNever, moved = -kNever, scaled = -kNever;
        bool       again = false; // not only once
        uint64_t   paint = 0;
    };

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
        const auto [it, fresh] = _seen.try_emplace(uint64_t{box.node->id} * 4u + box.generated);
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
            s.again = _now - s.changed < kRest;
            s.changed = _now;
            if (moves) s.moved = _now;
            if (scales) s.scaled = _now;
        }
        if (!s.again || _now - s.changed >= kRest) return OwnKind::None;
        if (st.opacity < 1.0f || st.filters || st.backdrop_filters) {
            const double px = std::min(_most, static_cast<double>(box.border_box.w) * static_cast<double>(box.border_box.h));
            if (px > _area) return OwnKind::None;
            _area -= px;
        }
        _rest_at = std::min(_rest_at, s.changed + kRest);
        return _now - s.scaled < kRest ? OwnKind::Scales : _now - s.moved < kRest ? OwnKind::Moves : OwnKind::Plain;
    }

    std::unordered_map<uint64_t, Seen> _seen;
    uint64_t _paint = 0;
    double   _now = 0.0, _rest_at = kNever, _area = 0.0, _most = 0.0;
};

} // namespace brwsr
