// Which boxes change their filters while the page is shown, by animations or scripts
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "gfx/paint.h"

#include <cstdint>
#include <unordered_map>

namespace brwsr {

class FilterWatch {
public:
    // For one call of build_display_list(): true for boxes whose filters are not what they were in one of the last paints
    OwnLayer start() {
        std::erase_if(_seen, [this](const auto& s) { return s.second.paint != _paint; }); // gone since the last one
        ++_paint;
        return [this](const LayoutBox& box) { return changes(box); };
    }

private:
    static constexpr uint64_t kPaints = 30;
    struct Seen {
        FilterList filters, backdrop;
        uint64_t   paint = 0, until = 0;
    };

    bool changes(const LayoutBox& box) {
        if (!box.node || box.generated == LayoutBox::OtherPseudo) return false;
        const auto [it, fresh] = _seen.try_emplace(uint64_t{box.node->id} * 4u + box.generated);
        Seen& s = it->second;
        const auto set = [](FilterList& to, const auto& now) {
            static const FilterList none;
            const FilterList& l = now ? *now : none;
            if (to == l) return false;
            to = l;
            return true;
        };
        const bool other = set(s.filters, box.style->filters), behind = set(s.backdrop, box.style->backdrop_filters);
        if (!fresh && (other || behind)) s.until = _paint + kPaints;
        s.paint = _paint;
        return s.until > _paint;
    }

    std::unordered_map<uint64_t, Seen> _seen;
    uint64_t _paint = 0;
};

} // namespace brwsr
